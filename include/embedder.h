#pragma once
#include <string>
#include <vector>
#include <memory>
#include <optional>
#include <thread>
#include <array>
#include <onnxruntime_cxx_api.h>

class WordPieceTokenizer;

class Embedder {
public:
    Embedder(const std::string& model_path, const std::string& vocab_path);
    ~Embedder();

    std::optional<std::vector<std::vector<float>>> embed_batch(const std::vector<std::string>& texts);

private:
    Ort::Env env;
    Ort::Session session;
    Ort::MemoryInfo memory_info{nullptr};
    
    std::array<const char*, 3> input_names;
    std::array<const char*, 1> output_names;
    
    std::unique_ptr<WordPieceTokenizer> tokenizer;
    
    std::vector<int64_t> input_ids_buf;
    std::vector<int64_t> attn_mask_buf;
    std::vector<int64_t> type_ids_buf;
};

