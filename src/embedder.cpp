#include "embedder.h"
#include <fstream>
#include <unordered_map>
#include <cmath>
#include <algorithm>
#include <cstring>
#include <immintrin.h>

class WordPieceTokenizer {
    std::unordered_map<std::string, int64_t> vocab;
    std::unordered_map<std::string, std::vector<int64_t>> cache;
    int64_t unk_id = 100;
    int64_t cls_id = 101;
    int64_t sep_id = 102;

public:
    void load(const std::string& path) {
        std::ifstream f(path);
        std::string line;
        int64_t id = 0;
        vocab.reserve(32000);
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            vocab[line] = id++;
        }
        if (vocab.count("[UNK]")) unk_id = vocab["[UNK]"];
        if (vocab.count("[CLS]")) cls_id = vocab["[CLS]"];
        if (vocab.count("[SEP]")) sep_id = vocab["[SEP]"];
    }

    std::vector<int64_t> encode(const std::string& text, size_t max_len = 256) {
        std::vector<int64_t> ids;
        ids.reserve(max_len);
        ids.push_back(cls_id);

        std::string word;
        word.reserve(64);
        
        for (size_t i = 0; i < text.size(); ++i) {
            char c = text[i];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!word.empty()) {
                    tokenize_word(word, ids, max_len);
                    word.clear();
                }
            } else {
                word += (c >= 'A' && c <= 'Z') ? (c + 32) : c;
            }
            if (ids.size() >= max_len - 1) break;
        }
        if (!word.empty() && ids.size() < max_len - 1) {
            tokenize_word(word, ids, max_len);
        }

        if (ids.size() > max_len - 1) ids.resize(max_len - 1);
        ids.push_back(sep_id);
        return ids;
    }

private:
    void tokenize_word(const std::string& word, std::vector<int64_t>& ids, size_t max_len) {
        auto cached = cache.find(word);
        if (cached != cache.end()) {
            for (auto id : cached->second) {
                if (ids.size() >= max_len - 1) return;
                ids.push_back(id);
            }
            return;
        }

        std::vector<int64_t> word_ids;
        auto it = vocab.find(word);
        if (it != vocab.end()) {
            word_ids.push_back(it->second);
        } else {
            size_t start = 0;
            while (start < word.size()) {
                size_t end = word.size();
                bool found = false;
                while (end > start) {
                    std::string sub = (start > 0) 
                        ? "##" + word.substr(start, end - start)
                        : word.substr(start, end - start);
                    
                    auto vit = vocab.find(sub);
                    if (vit != vocab.end()) {
                        word_ids.push_back(vit->second);
                        start = end;
                        found = true;
                        break;
                    }
                    --end;
                }
                if (!found) {
                    word_ids.push_back(unk_id);
                    ++start;
                }
            }
        }

        if (word.size() <= 20 && cache.size() < 50000) {
            cache[word] = word_ids;
        }

        for (auto id : word_ids) {
            if (ids.size() >= max_len - 1) return;
            ids.push_back(id);
        }
    }
};

Embedder::Embedder(const std::string& model_path, const std::string& vocab_path) 
    : env(ORT_LOGGING_LEVEL_WARNING, "vemory"), session(nullptr) {
    
    Ort::SessionOptions opts;
    
    int num_cores = std::thread::hardware_concurrency();
    if (num_cores == 0) num_cores = 4;
    
    opts.SetIntraOpNumThreads(num_cores);
    opts.SetInterOpNumThreads(num_cores);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    opts.SetExecutionMode(ExecutionMode::ORT_PARALLEL);
    
    opts.AddConfigEntry("session.intra_op.allow_spinning", "1");
    opts.AddConfigEntry("session.inter_op.allow_spinning", "1");

#ifdef _WIN32
    std::wstring wpath(model_path.begin(), model_path.end());
    session = Ort::Session(env, wpath.c_str(), opts);
#else
    session = Ort::Session(env, model_path.c_str(), opts);
#endif

    tokenizer = std::make_unique<WordPieceTokenizer>();
    tokenizer->load(vocab_path);
    
    memory_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

    input_names = {"input_ids", "attention_mask", "token_type_ids"};
    output_names = {"last_hidden_state"};
}

Embedder::~Embedder() = default;

inline void normalize_avx(float* vec, size_t len) {
#ifdef __AVX2__
    __m256 sum = _mm256_setzero_ps();
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        __m256 v = _mm256_loadu_ps(vec + i);
        sum = _mm256_fmadd_ps(v, v, sum);
    }
    float temp[8];
    _mm256_storeu_ps(temp, sum);
    float norm_sq = temp[0] + temp[1] + temp[2] + temp[3] + temp[4] + temp[5] + temp[6] + temp[7];
    for (; i < len; ++i) norm_sq += vec[i] * vec[i];
    
    float inv_norm = 1.0f / std::sqrt(norm_sq + 1e-12f);
    __m256 inv = _mm256_set1_ps(inv_norm);
    
    for (i = 0; i + 8 <= len; i += 8) {
        __m256 v = _mm256_loadu_ps(vec + i);
        _mm256_storeu_ps(vec + i, _mm256_mul_ps(v, inv));
    }
    for (; i < len; ++i) vec[i] *= inv_norm;
#else
    float sum_sq = 0.0f;
    for (size_t i = 0; i < len; ++i) sum_sq += vec[i] * vec[i];
    float inv_norm = 1.0f / std::sqrt(sum_sq + 1e-12f);
    for (size_t i = 0; i < len; ++i) vec[i] *= inv_norm;
#endif
}

std::optional<std::vector<std::vector<float>>> Embedder::embed_batch(const std::vector<std::string>& texts) {
    if (texts.empty()) return std::nullopt;

    size_t batch_sz = texts.size();
    size_t max_seq = 256;

    std::vector<std::vector<int64_t>> all_tokens;
    all_tokens.reserve(batch_sz);
    size_t actual_len = 0;

    for (const auto& t : texts) {
        auto toks = tokenizer->encode(t, max_seq);
        actual_len = std::max(actual_len, toks.size());
        all_tokens.push_back(std::move(toks));
    }

    size_t total = batch_sz * actual_len;
    
    input_ids_buf.resize(total);
    attn_mask_buf.resize(total);
    type_ids_buf.resize(total);
    
    std::memset(input_ids_buf.data(), 0, total * sizeof(int64_t));
    std::memset(attn_mask_buf.data(), 0, total * sizeof(int64_t));
    std::memset(type_ids_buf.data(), 0, total * sizeof(int64_t));

    for (size_t i = 0; i < batch_sz; ++i) {
        const auto& toks = all_tokens[i];
        size_t base = i * actual_len;
        for (size_t j = 0; j < toks.size(); ++j) {
            input_ids_buf[base + j] = toks[j];
            attn_mask_buf[base + j] = 1;
        }
    }

    std::array<int64_t, 2> shape = {(int64_t)batch_sz, (int64_t)actual_len};

    std::array<Ort::Value, 3> inputs = {
        Ort::Value::CreateTensor<int64_t>(memory_info, input_ids_buf.data(), total, shape.data(), 2),
        Ort::Value::CreateTensor<int64_t>(memory_info, attn_mask_buf.data(), total, shape.data(), 2),
        Ort::Value::CreateTensor<int64_t>(memory_info, type_ids_buf.data(), total, shape.data(), 2)
    };

    const char* in_names[] = {"input_ids", "attention_mask", "token_type_ids"};
    const char* out_names[] = {"last_hidden_state"};

    try {
        auto outputs = session.Run(Ort::RunOptions{nullptr}, in_names, inputs.data(), 3, out_names, 1);

        float* raw = outputs[0].GetTensorMutableData<float>();
        auto info = outputs[0].GetTensorTypeAndShapeInfo();
        auto out_shape = info.GetShape();
        
        int64_t b_dim = out_shape[0];
        int64_t s_dim = out_shape[1];
        int64_t h_dim = out_shape[2];

        std::vector<std::vector<float>> result;
        result.reserve(batch_sz);

        for (int64_t b = 0; b < b_dim; ++b) {
            std::vector<float> emb(h_dim, 0.0f);
            int cnt = 0;
            
            float* batch_ptr = raw + b * s_dim * h_dim;
            
            for (int64_t s = 0; s < s_dim; ++s) {
                if (attn_mask_buf[b * actual_len + s] == 0) continue;
                
                float* tok_ptr = batch_ptr + s * h_dim;
                for (int64_t h = 0; h < h_dim; ++h) {
                    emb[h] += tok_ptr[h];
                }
                ++cnt;
            }

            if (cnt > 0) {
                float inv = 1.0f / cnt;
                for (auto& v : emb) v *= inv;
            }

            normalize_avx(emb.data(), emb.size());
            result.push_back(std::move(emb));
        }

        return result;

    } catch (const Ort::Exception& e) {
        return std::nullopt;
    }
}

