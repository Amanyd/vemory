#pragma once
#include <string>
#include <vector>
#include <tree_sitter/api.h>

enum class ChunkType {
    Function,
    Class,
    Struct,
    Interface,
    CommentBlock,
    CodeFragment
};

struct Chunk {
    std::string content;
    int start_line;
    int end_line;
    ChunkType type;
    std::string signature;
};

class Chunker {
public:
    static std::vector<Chunk> chunk_file(
        const std::string& path,
        const std::string& content,
        int max_chunk_size = 50000
    );

    static const TSLanguage* get_language_for_file(const std::string& path);
};
