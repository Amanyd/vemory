#include "scanner.h"
#include <fstream>
#include <cstring>
#include <openssl/evp.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace fs = std::filesystem;

static const char HEX_CHARS[] = "0123456789abcdef";

Scanner::Scanner() {
    ignored_dirs = {
        ".git", ".svn", ".hg", ".vscode", ".idea", ".vs",
        "node_modules", "target", "build", "dist", "bin", "obj",
        "venv", ".venv", "__pycache__", ".pytest_cache", ".mypy_cache", ".tox", ".eggs",
        "vendor", "external", "third_party", "deps", "dependencies",
        "cmake-build-debug", "cmake-build-release", "CMakeFiles", "_deps",
        ".next", "out", "coverage", ".cache", ".gradle",
        "Pods", "DerivedData", ".build", ".swiftpm", "pods",
        "vcpkg_installed", "vcpkg", "packages"
    };

    valid_exts = {
        ".cpp", ".hpp", ".cc", ".cxx", ".c", ".h", ".hh",
        ".go", ".mod",
        ".py", ".pyi",
        ".js", ".jsx", ".mjs", ".cjs",
        ".ts", ".tsx",
        ".rs",
        ".lua",
        ".rb",
        ".java", ".kt", ".kts",
        ".cs",
        ".swift",
        ".vue", ".svelte"
    };
}

Scanner::~Scanner() {
    shutdown = true;
    cv.notify_all();
    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }
}

std::string Scanner::compute_sha256(const std::string& filepath) {
    int fd = open(filepath.c_str(), O_RDONLY);
    if (fd < 0) return "";

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size == 0) {
        close(fd);
        return "";
    }

    void* mapped = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    
    if (mapped == MAP_FAILED) return "";

    madvise(mapped, st.st_size, MADV_SEQUENTIAL);

    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, mapped, st.st_size);

    unsigned char hash[32];
    unsigned int len;
    EVP_DigestFinal_ex(ctx, hash, &len);
    EVP_MD_CTX_free(ctx);

    munmap(mapped, st.st_size);

    char hex[65];
    for (int i = 0; i < 32; ++i) {
        hex[i*2] = HEX_CHARS[hash[i] >> 4];
        hex[i*2+1] = HEX_CHARS[hash[i] & 0x0f];
    }
    hex[64] = '\0';
    return std::string(hex, 64);
}

bool Scanner::is_git_repo(const fs::path& root) {
    return fs::exists(root / ".git");
}

std::vector<FileEntry> Scanner::scan_with_git(const std::string& root) {
    std::vector<FileEntry> files;
    
    int pipefd[2];
    if (pipe(pipefd) == -1) return files;

    pid_t pid = fork();
    if (pid == -1) {
        close(pipefd[0]);
        close(pipefd[1]);
        return files;
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        close(STDERR_FILENO);
        chdir(root.c_str());
        execlp("git", "git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", nullptr);
        _exit(1);
    }

    close(pipefd[1]);

    std::string output;
    output.reserve(65536);
    char buf[8192];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
        output.append(buf, n);
    }
    close(pipefd[0]);

    int status;
    waitpid(pid, &status, 0);
    
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return files;

    files.reserve(output.size() / 30);
    fs::path root_abs = fs::absolute(root);
    size_t start = 0;
    
    while (start < output.size()) {
        size_t end = output.find('\0', start);
        if (end == std::string::npos) end = output.size();
        
        if (end > start) {
            std::string_view rel(output.data() + start, end - start);
            size_t dot = rel.rfind('.');
            if (dot != std::string_view::npos) {
                std::string ext(rel.substr(dot));
                if (valid_exts.count(ext)) {
                    // Check if any path component matches ignored_dirs
                    bool skip = false;
                    {
                        size_t seg_start = 0;
                        while (seg_start < rel.size()) {
                            size_t seg_end = rel.find('/', seg_start);
                            if (seg_end == std::string_view::npos) break; // last segment is filename
                            std::string dir_name(rel.substr(seg_start, seg_end - seg_start));
                            if (ignored_dirs.count(dir_name)) { skip = true; break; }
                            seg_start = seg_end + 1;
                        }
                    }
                    if (skip) { start = end + 1; continue; }

                    fs::path full = root_abs / rel;
                    std::string path_str = full.string();
                    struct stat st;
                    if (stat(path_str.c_str(), &st) == 0 && 
                        S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 5 * 1024 * 1024) {
                        files.push_back({path_str, st.st_mtime, (size_t)st.st_size, ""});
                    }
                }
            }
        }
        start = end + 1;
    }
    return files;
}

bool Scanner::should_ignore(const fs::path& p, bool is_dir) {
    std::string name = p.filename().string();
    if (name.empty() || name[0] == '.') return true;
    if (is_dir && ignored_dirs.count(name)) return true;
    return false;
}

std::vector<FileEntry> Scanner::scan(const std::string& root) {
    root_path = fs::absolute(root);
    
    if (is_git_repo(root_path)) {
        auto files = scan_with_git(root_path.string());
        if (!files.empty()) return files;
    }
    
    return scan_fallback();
}

std::vector<FileEntry> Scanner::scan_fallback() {
    results.clear();
    dir_queue.clear();
    shutdown = false;
    active = 0;

    dir_queue.push_back(root_path);

    int n = std::thread::hardware_concurrency();
    if (n == 0) n = 4;
    n = std::min(n, 8);

    workers.clear();
    for (int i = 0; i < n; ++i) {
        workers.emplace_back(&Scanner::worker, this);
    }

    {
        std::unique_lock<std::mutex> lk(mtx);
        cv.wait(lk, [this] { return dir_queue.empty() && active == 0; });
        shutdown = true;
    }
    cv.notify_all();

    for (auto& w : workers) {
        if (w.joinable()) w.join();
    }
    workers.clear();

    return std::move(results);
}

void Scanner::worker() {
    std::vector<fs::path> local_dirs;
    std::vector<FileEntry> local_files;
    local_dirs.reserve(64);
    local_files.reserve(256);

    while (true) {
        fs::path dir;
        {
            std::unique_lock<std::mutex> lk(mtx);
            cv.wait(lk, [this] { return !dir_queue.empty() || shutdown; });

            if (shutdown && dir_queue.empty()) return;
            if (dir_queue.empty()) continue;

            dir = std::move(dir_queue.back());
            dir_queue.pop_back();
            ++active;
        }

        local_dirs.clear();
        local_files.clear();

        try {
            for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied)) {
                bool is_dir = entry.is_directory();
                
                if (should_ignore(entry.path(), is_dir)) continue;

                if (is_dir) {
                    local_dirs.push_back(entry.path());
                } else if (entry.is_regular_file()) {
                    std::string ext = entry.path().extension().string();
                    if (!valid_exts.count(ext)) continue;

                    std::error_code ec;
                    auto sz = fs::file_size(entry, ec);
                    if (ec || sz == 0 || sz > 5 * 1024 * 1024) continue;

                    auto wt = fs::last_write_time(entry, ec);
                    if (ec) continue;

                    auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        wt - fs::file_time_type::clock::now() + std::chrono::system_clock::now()
                    );
                    long long ts = std::chrono::system_clock::to_time_t(sctp);

                    local_files.push_back({entry.path().string(), ts, sz, ""});
                }
            }
        } catch (...) {}

        {
            std::lock_guard<std::mutex> lk(mtx);
            for (auto& d : local_dirs) {
                dir_queue.push_back(std::move(d));
            }
        }
        if (!local_dirs.empty()) cv.notify_all();

        if (!local_files.empty()) {
            std::lock_guard<std::mutex> lk(result_mtx);
            for (auto& f : local_files) {
                results.push_back(std::move(f));
            }
        }

        {
            std::lock_guard<std::mutex> lk(mtx);
            --active;
        }
        cv.notify_all();
    }
}

std::string Scanner::read_file(const std::string& filepath) {
    int fd = open(filepath.c_str(), O_RDONLY);
    if (fd < 0) return "";

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 5 * 1024 * 1024) {
        close(fd);
        return "";
    }

    void* mapped = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);

    if (mapped == MAP_FAILED) return "";

    const char* data = static_cast<const char*>(mapped);
    
    if (memchr(data, '\0', std::min((size_t)st.st_size, (size_t)8192))) {
        munmap(mapped, st.st_size);
        return "";
    }

    std::string content(data, st.st_size);
    munmap(mapped, st.st_size);

    return content;
}
