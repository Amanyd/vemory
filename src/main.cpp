#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <cstring>
#include <csignal>

#include "database.h"
#include "embedder.h"
#include "scanner.h"
#include "chunker.h"
#include <simdjson.h>

constexpr int BATCH_SIZE = 64;
constexpr int MAX_QUERY_LEN = 8000;
constexpr int DEFAULT_LIMIT = 10;

static volatile bool g_running = true;

void handle_signal(int) { g_running = false; }

class JsonWriter {
    char buf[65536];
    char* ptr;
    char* end;

    void ensure(size_t n) {
        if (ptr + n >= end) flush();
    }

    void flush() {
        if (ptr > buf) {
            fwrite(buf, 1, ptr - buf, stdout);
            ptr = buf;
        }
    }

public:
    JsonWriter() : ptr(buf), end(buf + sizeof(buf) - 1) {}
    ~JsonWriter() { flush(); }

    void write_char(char c) { ensure(1); *ptr++ = c; }
    
    void write_raw(const char* s, size_t len) {
        if (len > 4096) {
            flush();
            fwrite(s, 1, len, stdout);
        } else {
            ensure(len);
            memcpy(ptr, s, len);
            ptr += len;
        }
    }
    
    void write_raw(const char* s) { write_raw(s, strlen(s)); }

    void write_escaped(const std::string& s) {
        ensure(s.size() * 2 + 2);
        *ptr++ = '"';
        for (char c : s) {
            switch (c) {
                case '"':  *ptr++ = '\\'; *ptr++ = '"'; break;
                case '\\': *ptr++ = '\\'; *ptr++ = '\\'; break;
                case '\n': *ptr++ = '\\'; *ptr++ = 'n'; break;
                case '\r': *ptr++ = '\\'; *ptr++ = 'r'; break;
                case '\t': *ptr++ = '\\'; *ptr++ = 't'; break;
                default:
                    if ((unsigned char)c < 0x20) {
                        *ptr++ = ' ';
                    } else {
                        *ptr++ = c;
                    }
            }
            if (ptr + 10 >= end) { flush(); ensure(s.size()); }
        }
        *ptr++ = '"';
    }

    void write_int(int64_t n) {
        ensure(24);
        ptr += snprintf(ptr, 24, "%lld", (long long)n);
    }

    void write_float(float f) {
        ensure(16);
        ptr += snprintf(ptr, 16, "%.4f", f);
    }

    void newline() { 
        ensure(1); 
        *ptr++ = '\n'; 
        flush();
        fflush(stdout);
    }
};

static JsonWriter jw;

void send_ok(const char* msg) {
    jw.write_raw(R"({"status":"ok","message":")");
    jw.write_raw(msg);
    jw.write_raw(R"(","results":[]})");
    jw.newline();
}

void send_error(const char* msg) {
    jw.write_raw(R"({"status":"error","message":")");
    jw.write_raw(msg);
    jw.write_raw(R"(","results":[]})");
    jw.newline();
}

void send_progress(int cur, int total, const char* phase) {
    jw.write_raw(R"({"status":"progress","current":)");
    jw.write_int(cur);
    jw.write_raw(R"(,"total":)");
    jw.write_int(total);
    jw.write_raw(R"(,"phase":")");
    jw.write_raw(phase);
    jw.write_raw(R"("})");
    jw.newline();
}

void send_results(const std::vector<SearchResult>& results) {
    jw.write_raw(R"({"status":"ok","message":"found","results":[)");
    
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        if (i > 0) jw.write_char(',');
        
        jw.write_raw(R"({"path":)");
        jw.write_escaped(r.path);
        jw.write_raw(R"(,"line":)");
        jw.write_int(r.start_line);
        jw.write_raw(R"(,"end_line":)");
        jw.write_int(r.end_line);
        jw.write_raw(R"(,"score":)");
        jw.write_float(r.score);
        jw.write_raw(R"(,"signature":)");
        jw.write_escaped(r.signature);
        jw.write_raw(R"(,"snippet":)");
        
        if (r.snippet.size() > 1500) {
            jw.write_escaped(r.snippet.substr(0, 1500));
        } else {
            jw.write_escaped(r.snippet);
        }
        jw.write_char('}');
    }
    
    jw.write_raw("]}");
    jw.newline();
}

void send_stats(long long files, long long chunks) {
    jw.write_raw(R"({"status":"ok","message":"stats","files":)");
    jw.write_int(files);
    jw.write_raw(R"(,"chunks":)");
    jw.write_int(chunks);
    jw.write_raw(R"(,"results":[]})");
    jw.newline();
}

int main(int argc, char* argv[]) {
    std::ios_base::sync_with_stdio(false);
    std::cin.tie(nullptr);
    
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    std::string root = ".";
    std::string model_dir = "models";
    
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--models") == 0 && i + 1 < argc) {
            model_dir = argv[++i];
        } else if (argv[i][0] != '-') {
            root = argv[i];
        }
    }

    std::string db_path = root + "/.vemory.db";
    std::string model_path = model_dir + "/all-MiniLM-L6-v2.onnx";
    std::string vocab_path = model_dir + "/vocab.txt";

    Database db(db_path);
    if (!db.initialize()) {
        send_error("db_init_failed");
        return 1;
    }

    std::ifstream mf(model_path);
    if (!mf.good()) {
        send_error("model_not_found");
        return 1;
    }
    mf.close();

    Embedder embedder(model_path, vocab_path);
    Scanner scanner;

    simdjson::ondemand::parser json_parser;
    std::string line;
    line.reserve(16384);

    send_ok("ready");

    while (g_running && std::getline(std::cin, line)) {
        if (line.empty()) continue;

        try {
            simdjson::padded_string padded(line);
            auto doc = json_parser.iterate(padded);
            
            std::string_view cmd;
            auto cmd_err = doc["command"].get_string().get(cmd);
            if (cmd_err) {
                send_error("invalid_command");
                continue;
            }

            if (cmd == "index") {
                auto files = scanner.scan(root);
                
                std::vector<std::pair<std::string, std::string>> to_index;
                to_index.reserve(files.size());

                for (auto& f : files) {
                    std::string hash = Scanner::compute_sha256(f.path);
                    if (hash.empty()) continue;
                    if (db.needs_reindexing(f.path, hash)) {
                        to_index.emplace_back(f.path, hash);
                    }
                }

                if (to_index.empty()) {
                    send_ok("up_to_date");
                    continue;
                }

                send_progress(0, to_index.size(), "indexing");

                struct BatchItem { long long fid; Chunk chunk; };
                std::vector<std::string> texts;
                std::vector<BatchItem> metas;
                texts.reserve(BATCH_SIZE);
                metas.reserve(BATCH_SIZE);

                int total_chunks = 0;
                int processed = 0;

                auto flush = [&]() {
                    if (texts.empty()) return;
                    
                    auto embs = embedder.embed_batch(texts);
                    if (!embs || embs->size() != texts.size()) {
                        texts.clear();
                        metas.clear();
                        return;
                    }

                    db.transaction_begin();
                    for (size_t i = 0; i < embs->size(); ++i) {
                        db.save_chunk(metas[i].fid, metas[i].chunk, (*embs)[i]);
                    }
                    db.transaction_commit();
                    
                    total_chunks += texts.size();
                    texts.clear();
                    metas.clear();
                };

                for (auto& [path, hash] : to_index) {
                    std::string content = Scanner::read_file(path);
                    if (content.empty()) continue;

                    long long fid = db.register_file(path, 0, hash);
                    auto chunks = Chunker::chunk_file(path, content);

                    for (auto& c : chunks) {
                        std::string txt = c.signature.empty() 
                            ? c.content 
                            : c.signature + "\n" + c.content;
                        
                        texts.push_back(std::move(txt));
                        metas.push_back({fid, std::move(c)});

                        if (texts.size() >= BATCH_SIZE) flush();
                    }

                    if (++processed % 20 == 0) {
                        send_progress(processed, to_index.size(), "indexing");
                    }
                }

                flush();
                db.vacuum();

                char msg[128];
                snprintf(msg, sizeof(msg), "indexed_%d_chunks_%zu_files", total_chunks, to_index.size());
                send_ok(msg);
            }
            else if (cmd == "search") {
                std::string_view query;
                auto q_err = doc["query"].get_string().get(query);
                if (q_err || query.empty()) {
                    send_error("missing_query");
                    continue;
                }

                if (query.size() > MAX_QUERY_LEN) {
                    send_error("query_too_long");
                    continue;
                }

                int64_t limit = DEFAULT_LIMIT;
                auto limit_err = doc["limit"].get_int64().get(limit);
                (void)limit_err;
                if (limit < 1) limit = 1;
                if (limit > 50) limit = 50;

                auto emb = embedder.embed_batch({std::string(query)});
                if (!emb || emb->empty()) {
                    send_error("embed_failed");
                    continue;
                }

                auto results = db.search((*emb)[0], std::string(query), limit);
                send_results(results);
            }
            else if (cmd == "stats") {
                send_stats(db.file_count(), db.chunk_count());
            }
            else if (cmd == "exit" || cmd == "quit") {
                break;
            }
            else {
                send_error("unknown_command");
            }

        } catch (...) {
            send_error("parse_error");
        }
    }

    return 0;
}
