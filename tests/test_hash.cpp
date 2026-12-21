#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "nyxo/security/hash.h"

using nyxo::security::Sha256;
using nyxo::security::sha256Hex;

TEST(Hash, KnownVectors) {
    EXPECT_EQ(sha256Hex(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(sha256Hex("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Hash, StreamingMatchesOneShot) {
    std::string data(3 * 1024 * 1024 + 7, 'x');
    for (std::size_t i = 0; i < data.size(); i += 7919) {
        data[i] = static_cast<char>('a' + (i % 26));
    }

    Sha256 streamed;
    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t n = std::min<std::size_t>(65536, data.size() - offset);
        streamed.update(std::string_view(data).substr(offset, n));
        offset += n;
    }

    EXPECT_EQ(streamed.finishHex(), sha256Hex(data));
}

TEST(Hash, FinishIsTerminal) {
    Sha256 h;
    h.update("abc");
    (void)h.finish();
    EXPECT_THROW((void)h.finish(), std::logic_error);
    EXPECT_THROW(h.update("more"), std::logic_error);
}

TEST(Hash, ConstantTimeCompare) {
    const auto a = sha256Hex("abc");
    const auto b = sha256Hex("abc");
    const auto c = sha256Hex("abd");
    EXPECT_TRUE(nyxo::security::equalConstantTime(
        std::as_bytes(std::span{a.data(), a.size()}),
        std::as_bytes(std::span{b.data(), b.size()})));
    EXPECT_FALSE(nyxo::security::equalConstantTime(
        std::as_bytes(std::span{a.data(), a.size()}),
        std::as_bytes(std::span{c.data(), c.size()})));
}
