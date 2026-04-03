#include "database.h"
#include <cstring>
#include <algorithm>
#include <cmath>

extern "C" int sqlite3_vec_init(sqlite3* db, char** pzErrMsg, const sqlite3_api_routines* pApi);

static int vec_init_wrapper(sqlite3* db, char** pzErrMsg, const sqlite3_api_routines* pApi) {
    return sqlite3_vec_init(db, pzErrMsg, pApi);
}

Database::Database(const std::string& db_path) : path(db_path), db(nullptr) {
    static bool auto_ext_registered = false;
    if (!auto_ext_registered) {
        sqlite3_auto_extension((void(*)(void))vec_init_wrapper);
        auto_ext_registered = true;
    }
}

Database::~Database() {
    finalize_statements();
    if (db) sqlite3_close(db);
}

void Database::finalize_statements() {
    sqlite3_stmt* stmts[] = {
        stmt_check_hash, stmt_get_file_id, stmt_insert_file, stmt_update_file,
        stmt_insert_chunk, stmt_insert_vec, stmt_insert_fts,
        stmt_delete_chunks, stmt_delete_vecs, stmt_delete_fts,
        stmt_search_vec, stmt_search_fts, stmt_get_details
    };
    for (auto s : stmts) if (s) sqlite3_finalize(s);
}

bool Database::initialize() {
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
    if (sqlite3_open_v2(path.c_str(), &db, flags, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA mmap_size=2147483648", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA cache_size=-128000", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA temp_store=MEMORY", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA page_size=8192", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA busy_timeout=5000", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA locking_mode=NORMAL", nullptr, nullptr, nullptr);

    const char* schema = R"(
        CREATE TABLE IF NOT EXISTS files (
            id INTEGER PRIMARY KEY,
            path TEXT UNIQUE NOT NULL,
            last_modified INTEGER,
            content_hash TEXT NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_files_hash ON files(content_hash);

        CREATE TABLE IF NOT EXISTS chunks (
            id INTEGER PRIMARY KEY,
            file_id INTEGER NOT NULL,
            content TEXT NOT NULL,
            start_line INTEGER,
            end_line INTEGER,
            signature TEXT,
            type INTEGER,
            FOREIGN KEY(file_id) REFERENCES files(id) ON DELETE CASCADE
        );
        CREATE INDEX IF NOT EXISTS idx_chunks_file ON chunks(file_id);

        CREATE VIRTUAL TABLE IF NOT EXISTS vec_items USING vec0(
            embedding float[384]
        );

        CREATE VIRTUAL TABLE IF NOT EXISTS fts_items USING fts5(
            content,
            tokenize='trigram'
        );
    )";

    char* err = nullptr;
    if (sqlite3_exec(db, schema, nullptr, nullptr, &err) != SQLITE_OK) {
        sqlite3_free(err);
        return false;
    }

    sqlite3_exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);

    prepare_statements();
    return true;
}

void Database::prepare_statements() {
    sqlite3_prepare_v3(db, "SELECT content_hash FROM files WHERE path=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_check_hash, nullptr);
    sqlite3_prepare_v3(db, "SELECT id FROM files WHERE path=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_get_file_id, nullptr);
    sqlite3_prepare_v3(db, "INSERT INTO files(path,last_modified,content_hash) VALUES(?,?,?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_insert_file, nullptr);
    sqlite3_prepare_v3(db, "UPDATE files SET last_modified=?,content_hash=? WHERE id=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_update_file, nullptr);

    sqlite3_prepare_v3(db, "INSERT INTO chunks(file_id,content,start_line,end_line,signature,type) VALUES(?,?,?,?,?,?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_insert_chunk, nullptr);
    sqlite3_prepare_v3(db, "INSERT INTO vec_items(rowid,embedding) VALUES(?,?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_insert_vec, nullptr);
    sqlite3_prepare_v3(db, "INSERT INTO fts_items(rowid,content) VALUES(?,?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_insert_fts, nullptr);

    sqlite3_prepare_v3(db, "DELETE FROM chunks WHERE file_id=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_delete_chunks, nullptr);
    sqlite3_prepare_v3(db, "DELETE FROM vec_items WHERE rowid IN (SELECT id FROM chunks WHERE file_id=?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_delete_vecs, nullptr);
    sqlite3_prepare_v3(db, "DELETE FROM fts_items WHERE rowid IN (SELECT id FROM chunks WHERE file_id=?)", -1, SQLITE_PREPARE_PERSISTENT, &stmt_delete_fts, nullptr);

    sqlite3_prepare_v3(db, "SELECT rowid,distance FROM vec_items WHERE embedding MATCH ? AND k=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_search_vec, nullptr);
    sqlite3_prepare_v3(db, "SELECT rowid,rank FROM fts_items WHERE fts_items MATCH ? ORDER BY rank LIMIT ?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_search_fts, nullptr);
    sqlite3_prepare_v3(db, "SELECT f.path,c.content,c.start_line,c.end_line,c.signature FROM chunks c JOIN files f ON f.id=c.file_id WHERE c.id=?", -1, SQLITE_PREPARE_PERSISTENT, &stmt_get_details, nullptr);
}

bool Database::transaction_begin() {
    return sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool Database::transaction_commit() {
    return sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool Database::transaction_rollback() {
    return sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool Database::needs_reindexing(const std::string& file_path, const std::string& current_hash) {
    sqlite3_reset(stmt_check_hash);
    sqlite3_bind_text(stmt_check_hash, 1, file_path.c_str(), file_path.size(), SQLITE_STATIC);

    if (sqlite3_step(stmt_check_hash) == SQLITE_ROW) {
        const char* stored = (const char*)sqlite3_column_text(stmt_check_hash, 0);
        if (stored && current_hash.size() == (size_t)sqlite3_column_bytes(stmt_check_hash, 0)) {
            return memcmp(stored, current_hash.c_str(), current_hash.size()) != 0;
        }
    }
    return true;
}

long long Database::register_file(const std::string& file_path, long long ts, const std::string& hash) {
    sqlite3_reset(stmt_get_file_id);
    sqlite3_bind_text(stmt_get_file_id, 1, file_path.c_str(), file_path.size(), SQLITE_STATIC);

    long long fid = -1;
    if (sqlite3_step(stmt_get_file_id) == SQLITE_ROW) {
        fid = sqlite3_column_int64(stmt_get_file_id, 0);

        clear_file_chunks(fid);

        sqlite3_reset(stmt_update_file);
        sqlite3_bind_int64(stmt_update_file, 1, ts);
        sqlite3_bind_text(stmt_update_file, 2, hash.c_str(), hash.size(), SQLITE_STATIC);
        sqlite3_bind_int64(stmt_update_file, 3, fid);
        sqlite3_step(stmt_update_file);
    } else {
        sqlite3_reset(stmt_insert_file);
        sqlite3_bind_text(stmt_insert_file, 1, file_path.c_str(), file_path.size(), SQLITE_STATIC);
        sqlite3_bind_int64(stmt_insert_file, 2, ts);
        sqlite3_bind_text(stmt_insert_file, 3, hash.c_str(), hash.size(), SQLITE_STATIC);
        sqlite3_step(stmt_insert_file);
        fid = sqlite3_last_insert_rowid(db);
    }
    return fid;
}

bool Database::clear_file_chunks(long long fid) {
    sqlite3_reset(stmt_delete_fts);
    sqlite3_bind_int64(stmt_delete_fts, 1, fid);
    sqlite3_step(stmt_delete_fts);

    sqlite3_reset(stmt_delete_vecs);
    sqlite3_bind_int64(stmt_delete_vecs, 1, fid);
    sqlite3_step(stmt_delete_vecs);

    sqlite3_reset(stmt_delete_chunks);
    sqlite3_bind_int64(stmt_delete_chunks, 1, fid);
    sqlite3_step(stmt_delete_chunks);

    return true;
}

bool Database::save_chunk(long long fid, const Chunk& c, const std::vector<float>& vec) {
    sqlite3_reset(stmt_insert_chunk);
    sqlite3_bind_int64(stmt_insert_chunk, 1, fid);
    sqlite3_bind_text(stmt_insert_chunk, 2, c.content.c_str(), c.content.size(), SQLITE_STATIC);
    sqlite3_bind_int(stmt_insert_chunk, 3, c.start_line);
    sqlite3_bind_int(stmt_insert_chunk, 4, c.end_line);
    sqlite3_bind_text(stmt_insert_chunk, 5, c.signature.c_str(), c.signature.size(), SQLITE_STATIC);
    sqlite3_bind_int(stmt_insert_chunk, 6, static_cast<int>(c.type));

    if (sqlite3_step(stmt_insert_chunk) != SQLITE_DONE) return false;
    long long cid = sqlite3_last_insert_rowid(db);

    sqlite3_reset(stmt_insert_vec);
    sqlite3_bind_int64(stmt_insert_vec, 1, cid);
    sqlite3_bind_blob(stmt_insert_vec, 2, vec.data(), vec.size() * sizeof(float), SQLITE_STATIC);
    sqlite3_step(stmt_insert_vec);

    sqlite3_reset(stmt_insert_fts);
    sqlite3_bind_int64(stmt_insert_fts, 1, cid);
    sqlite3_bind_text(stmt_insert_fts, 2, c.content.c_str(), c.content.size(), SQLITE_STATIC);
    sqlite3_step(stmt_insert_fts);

    return true;
}

std::vector<SearchResult> Database::search(const std::vector<float>& qvec, const std::string& qtext, int limit) {
    constexpr float RRF_K = 60.0f;
    constexpr float VEC_WEIGHT = 1.0f;
    constexpr float FTS_WEIGHT = 0.8f;

    scores_map.clear();

    sqlite3_reset(stmt_search_vec);
    sqlite3_bind_blob(stmt_search_vec, 1, qvec.data(), qvec.size() * sizeof(float), SQLITE_STATIC);
    sqlite3_bind_int(stmt_search_vec, 2, limit * 4);

    int r = 1;
    while (sqlite3_step(stmt_search_vec) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(stmt_search_vec, 0);
        float dist = sqlite3_column_double(stmt_search_vec, 1);
        scores_map[id].vec_score = VEC_WEIGHT / (RRF_K + r);
        scores_map[id].distance = dist;
        ++r;
    }

    sqlite3_reset(stmt_search_fts);
    sqlite3_bind_text(stmt_search_fts, 1, qtext.c_str(), qtext.size(), SQLITE_STATIC);
    sqlite3_bind_int(stmt_search_fts, 2, limit * 4);

    r = 1;
    while (sqlite3_step(stmt_search_fts) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(stmt_search_fts, 0);
        scores_map[id].fts_score = FTS_WEIGHT / (RRF_K + r);
        ++r;
    }

    ranked.clear();
    ranked.reserve(scores_map.size());
    for (auto& [id, s] : scores_map) {
        float combined = s.vec_score + s.fts_score;
        if (s.vec_score > 0 && s.fts_score > 0) combined *= 1.2f;
        ranked.push_back({combined, id});
    }

    if (ranked.size() > (size_t)limit) {
        std::partial_sort(ranked.begin(), ranked.begin() + limit, ranked.end(),
            [](const auto& a, const auto& b) { return a.first > b.first; });
        ranked.resize(limit);
    } else {
        std::sort(ranked.begin(), ranked.end(),
            [](const auto& a, const auto& b) { return a.first > b.first; });
    }

    std::vector<SearchResult> out;
    out.reserve(ranked.size());

    for (const auto& [score, id] : ranked) {
        sqlite3_reset(stmt_get_details);
        sqlite3_bind_int64(stmt_get_details, 1, id);

        if (sqlite3_step(stmt_get_details) == SQLITE_ROW) {
            const char* p = (const char*)sqlite3_column_text(stmt_get_details, 0);
            const char* content = (const char*)sqlite3_column_text(stmt_get_details, 1);
            const char* sig = (const char*)sqlite3_column_text(stmt_get_details, 4);

            out.push_back({
                p ? p : "",
                content ? content : "",
                sqlite3_column_int(stmt_get_details, 2),
                sqlite3_column_int(stmt_get_details, 3),
                score,
                sig ? sig : ""
            });
        }
    }

    return out;
}

void Database::vacuum() {
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
}

long long Database::chunk_count() {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM chunks", -1, &st, nullptr);
    long long cnt = 0;
    if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return cnt;
}

long long Database::file_count() {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM files", -1, &st, nullptr);
    long long cnt = 0;
    if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return cnt;
}
