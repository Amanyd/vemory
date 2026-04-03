#pragma once
#include <string>
#include <vector>
#include <unordered_map>
#include <sqlite3.h>
#include "chunker.h"

struct SearchResult {
    std::string path;
    std::string snippet;
    int start_line;
    int end_line;
    float score;
    std::string signature;
};

class Database {
public:
    explicit Database(const std::string& db_path);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    bool initialize();
    bool needs_reindexing(const std::string& path, const std::string& current_hash);
    long long register_file(const std::string& path, long long timestamp, const std::string& hash);

    bool transaction_begin();
    bool transaction_commit();
    bool transaction_rollback();

    bool save_chunk(long long file_id, const Chunk& chunk, const std::vector<float>& vec);
    bool clear_file_chunks(long long file_id);

    std::vector<SearchResult> search(
        const std::vector<float>& query_vec,
        const std::string& query_text,
        int limit = 10
    );

    void vacuum();
    long long chunk_count();
    long long file_count();

private:
    std::string path;
    sqlite3* db = nullptr;

    sqlite3_stmt* stmt_check_hash = nullptr;
    sqlite3_stmt* stmt_get_file_id = nullptr;
    sqlite3_stmt* stmt_insert_file = nullptr;
    sqlite3_stmt* stmt_update_file = nullptr;

    sqlite3_stmt* stmt_insert_chunk = nullptr;
    sqlite3_stmt* stmt_insert_vec = nullptr;
    sqlite3_stmt* stmt_insert_fts = nullptr;

    sqlite3_stmt* stmt_delete_chunks = nullptr;
    sqlite3_stmt* stmt_delete_vecs = nullptr;
    sqlite3_stmt* stmt_delete_fts = nullptr;

    sqlite3_stmt* stmt_search_vec = nullptr;
    sqlite3_stmt* stmt_search_fts = nullptr;
    sqlite3_stmt* stmt_get_details = nullptr;

    struct RankScore {
        float vec_score = 0;
        float fts_score = 0;
        float distance = 0;
    };
    std::unordered_map<long long, RankScore> scores_map;
    std::vector<std::pair<float, long long>> ranked;

    void finalize_statements();
    void prepare_statements();
};
