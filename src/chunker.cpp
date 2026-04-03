#include "chunker.h"
#include <cstring>
#include <unordered_map>

extern "C" const TSLanguage* tree_sitter_cpp();
extern "C" const TSLanguage* tree_sitter_go();
extern "C" const TSLanguage* tree_sitter_python();
extern "C" const TSLanguage* tree_sitter_javascript();
extern "C" const TSLanguage* tree_sitter_typescript();
extern "C" const TSLanguage* tree_sitter_tsx();
extern "C" const TSLanguage* tree_sitter_rust();
extern "C" const TSLanguage* tree_sitter_lua();

namespace {

const char* Q_CPP = R"(
(function_definition) @func
(class_specifier) @class
(struct_specifier) @struct
(template_declaration) @template
(namespace_definition) @ns
)";

const char* Q_GO = R"(
(function_declaration) @func
(method_declaration) @method
(type_declaration) @type
(type_spec) @type
)";

const char* Q_PY = R"(
(function_definition) @func
(class_definition) @class
(decorated_definition) @func
)";

const char* Q_JS = R"(
(function_declaration) @func
(arrow_function) @func
(class_declaration) @class
(method_definition) @method
(variable_declarator) @var
)";

const char* Q_TS = R"(
(function_declaration) @func
(arrow_function) @func
(class_declaration) @class
(method_definition) @method
(interface_declaration) @iface
(type_alias_declaration) @type
(enum_declaration) @enum
)";

const char* Q_RS = R"(
(function_item) @func
(impl_item) @impl
(struct_item) @struct
(enum_item) @enum
(trait_item) @trait
(mod_item) @mod
)";

const char* Q_LUA = R"(
(function_declaration) @func
(function_definition) @func
(local_function) @func
)";

struct LangInfo {
    const TSLanguage* (*get_lang)();
    const char* query;
};

std::unordered_map<std::string, LangInfo> EXT_MAP = {
    {".cpp", {tree_sitter_cpp, Q_CPP}},
    {".hpp", {tree_sitter_cpp, Q_CPP}},
    {".cc",  {tree_sitter_cpp, Q_CPP}},
    {".cxx", {tree_sitter_cpp, Q_CPP}},
    {".c",   {tree_sitter_cpp, Q_CPP}},
    {".h",   {tree_sitter_cpp, Q_CPP}},
    {".hh",  {tree_sitter_cpp, Q_CPP}},
    {".go",  {tree_sitter_go, Q_GO}},
    {".py",  {tree_sitter_python, Q_PY}},
    {".pyi", {tree_sitter_python, Q_PY}},
    {".js",  {tree_sitter_javascript, Q_JS}},
    {".jsx", {tree_sitter_javascript, Q_JS}},
    {".mjs", {tree_sitter_javascript, Q_JS}},
    {".cjs", {tree_sitter_javascript, Q_JS}},
    {".ts",  {tree_sitter_typescript, Q_TS}},
    {".tsx", {tree_sitter_tsx, Q_TS}},
    {".rs",  {tree_sitter_rust, Q_RS}},
    {".lua", {tree_sitter_lua, Q_LUA}},
};

thread_local TSParser* tl_parser = nullptr;
thread_local const TSLanguage* tl_lang = nullptr;

TSParser* get_parser(const TSLanguage* lang) {
    if (!tl_parser) {
        tl_parser = ts_parser_new();
    }
    if (tl_lang != lang) {
        ts_parser_set_language(tl_parser, lang);
        tl_lang = lang;
    }
    return tl_parser;
}

inline std::string_view make_signature(const char* data, size_t len) {
    size_t end = 0;
    while (end < len && end < 150 && data[end] != '\n') ++end;
    return std::string_view(data, end);
}

inline ChunkType map_capture(const char* name, uint32_t len) {
    if (len == 4 && memcmp(name, "func", 4) == 0) return ChunkType::Function;
    if (len == 6 && memcmp(name, "method", 6) == 0) return ChunkType::Function;
    if (len == 5 && memcmp(name, "class", 5) == 0) return ChunkType::Class;
    if (len == 6 && memcmp(name, "struct", 6) == 0) return ChunkType::Struct;
    if (len == 4 && memcmp(name, "impl", 4) == 0) return ChunkType::Class;
    if (len == 5 && memcmp(name, "iface", 5) == 0) return ChunkType::Interface;
    if (len == 5 && memcmp(name, "trait", 5) == 0) return ChunkType::Interface;
    if (len == 4 && memcmp(name, "type", 4) == 0) return ChunkType::Struct;
    if (len == 4 && memcmp(name, "enum", 4) == 0) return ChunkType::Struct;
    return ChunkType::CodeFragment;
}

}

std::vector<Chunk> Chunker::chunk_file(const std::string& path, const std::string& content, int max_chunk_size) {
    std::vector<Chunk> out;
    
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return out;
    
    std::string ext = path.substr(dot);
    auto it = EXT_MAP.find(ext);
    if (it == EXT_MAP.end()) return out;

    const TSLanguage* lang = it->second.get_lang();
    const char* qstr = it->second.query;
    
    TSParser* parser = get_parser(lang);
    TSTree* tree = ts_parser_parse_string(parser, nullptr, content.data(), content.size());
    if (!tree) return out;

    uint32_t err_off;
    TSQueryError err_type;
    TSQuery* query = ts_query_new(lang, qstr, strlen(qstr), &err_off, &err_type);
    if (!query) {
        ts_tree_delete(tree);
        return out;
    }

    TSQueryCursor* cursor = ts_query_cursor_new();
    ts_query_cursor_exec(cursor, query, ts_tree_root_node(tree));

    out.reserve(64);

    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        for (uint16_t i = 0; i < match.capture_count; ++i) {
            TSNode node = match.captures[i].node;

            uint32_t sb = ts_node_start_byte(node);
            uint32_t eb = ts_node_end_byte(node);
            
            if (eb > content.size()) eb = content.size();
            if (sb >= eb) continue;
            
            size_t len = eb - sb;
            if (len < 10 || len > 50000) continue;

            uint32_t name_len;
            const char* cap_name = ts_query_capture_name_for_id(query, match.captures[i].index, &name_len);

            const char* ptr = content.data() + sb;
            auto sig_view = make_signature(ptr, len);

            out.push_back({
                std::string(ptr, len),
                (int)(ts_node_start_point(node).row + 1),
                (int)(ts_node_end_point(node).row + 1),
                map_capture(cap_name, name_len),
                std::string(sig_view)
            });
        }
    }

    ts_query_cursor_delete(cursor);
    ts_query_delete(query);
    ts_tree_delete(tree);

    return out;
}

const TSLanguage* Chunker::get_language_for_file(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return nullptr;
    
    std::string ext = path.substr(dot);
    auto it = EXT_MAP.find(ext);
    if (it == EXT_MAP.end()) return nullptr;
    
    return it->second.get_lang();
}
