// Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
// CRC32C of a64_crc.h: the known value, the plain table and the instruction give the same for all lengths and places, one changed bit is always seen, and so is another length.
#include <cstdio>
#include <vector>
#include "a64_crc.h"
using namespace Dynarmic::Backend::X64::Saved;
int main() {
    int bad = 0;
    const auto want = [&](bool ok, const char* what) { if (!ok) { bad++; std::printf("BAD %s\n", what); } };
    const auto* t = reinterpret_cast<const std::uint8_t*>("123456789");
    want(Crc::Plain(t, 9) == 0xE3069283, "the known value, plain");
    if (!Crc::HasInstruction()) { std::puts("no instruction here: only the table was tested"); return bad != 0; }
    want(Crc::Fast(t, 9) == 0xE3069283, "the known value, instruction");
    std::vector<std::uint8_t> v(1 << 20);
    std::uint64_t x = 1;
    for (auto& b : v) { x = x * 6364136223846793005u + 1442695040888963407u; b = static_cast<std::uint8_t>(x >> 56); }
    for (std::size_t at = 0; at < 8; at++) for (std::size_t n = 0; n < 600; n++) want(Crc::Plain(&v[at], n) == Crc::Fast(&v[at], n), "plain and instruction differ");
    want(Crc::Plain(v.data(), v.size()) == Crc::Fast(v.data(), v.size()), "1 MiB");
    const Sum s = SumOf(v.data(), 4096);
    for (std::size_t i = 0; i < 4096 * 8; i++) { v[i / 8] ^= 1 << i % 8; want(SumOf(v.data(), 4096) != s, "one bit not seen"); v[i / 8] ^= 1 << i % 8; }
    want(SumOf(v.data(), 4096) == s, "the same again");
    std::vector<std::uint8_t> z(64);
    want(SumOf(z.data(), 32) != SumOf(z.data(), 33), "another length");
    std::printf("CRC %s\n", bad ? "FAIL" : "PASS");
    return bad != 0;
}
