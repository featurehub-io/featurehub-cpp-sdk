#ifndef FEATUREHUB_SRC_HASH_H_
#define FEATUREHUB_SRC_HASH_H_

#include <cstdint>
#include <string>
#include <string_view>

namespace featurehub::internal {

// MurmurHash3 x86 32-bit, seed 0.
uint32_t Murmur3(std::string_view data);
// SHA-256 as 64 lowercase hex characters.
std::string Sha256Hex(std::string_view data);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_HASH_H_
