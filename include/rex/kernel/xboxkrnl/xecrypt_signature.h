/**
 * @brief Xbox 360 XeCrypt signature blocks and rotating checksum.
 * @copyright Copyright (c) 2026 ReXGlue fork contributors
 * @license BSD 3-Clause License
 */
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace rex::kernel::xboxkrnl {

using SignatureBlock = std::array<uint8_t, 256>;
using SignatureHash = std::array<uint8_t, 20>;
using SignatureSalt = std::array<uint8_t, 10>;

SignatureBlock FormatSignature(const SignatureHash& hash, const SignatureSalt& salt);
bool CreateSignatureBlock(const SignatureHash& hash, const SignatureSalt& salt,
                          const SignatureBlock& modulus, uint32_t exponent, SignatureBlock& result);
bool VerifySignatureBlock(const SignatureBlock& signature, const SignatureHash& hash,
                          const SignatureSalt& salt, const SignatureBlock& modulus,
                          uint32_t exponent);
SignatureHash RotSumSha(std::span<const uint8_t> first, std::span<const uint8_t> second);

}  // namespace rex::kernel::xboxkrnl
