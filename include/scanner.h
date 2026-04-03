#pragma once
#include <string>
#include <vector>
#include <filesystem>
#include <unordered_set>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <thread>

struct FileEntry {
    std::string path;
    long long last_modified;
    size_t file_size;
    std::string content_hash;
};

class Scanner {
public:
    Scanner();
    ~Scanner();

    std::vector<FileEntry> scan(const std::string& root);
    static std::string read_file(const std::string& path);
    static std::string compute_sha256(const std::string& path);

private:
    void worker();
    bool is_git_repo(const std::filesystem::path& root);
    std::vector<FileEntry> scan_with_git(const std::string& root);
    std::vector<FileEntry> scan_fallback();
    bool should_ignore(const std::filesystem::path& p, bool is_dir);

    std::filesystem::path root_path;
    std::vector<FileEntry> results;
    std::unordered_set<std::string> ignored_dirs;
    std::unordered_set<std::string> valid_exts;

    std::mutex mtx;
    std::mutex result_mtx;
    std::vector<std::filesystem::path> dir_queue;
    std::atomic<int> active{0};
    std::atomic<bool> shutdown{false};
    std::condition_variable cv;
    std::vector<std::thread> workers;
};
