#include "utils_hash.h"
#include <openssl/evp.h>

namespace Utils {

static const char HEX[] = "0123456789abcdef";

std::string sha256_string(const std::string& data) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return "";

    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, data.data(), data.size());

    unsigned char hash[32];
    unsigned int len;
    EVP_DigestFinal_ex(ctx, hash, &len);
    EVP_MD_CTX_free(ctx);

    char out[65];
    for (int i = 0; i < 32; ++i) {
        out[i*2] = HEX[hash[i] >> 4];
        out[i*2+1] = HEX[hash[i] & 0x0f];
    }
    out[64] = '\0';
    return std::string(out, 64);
}

}
