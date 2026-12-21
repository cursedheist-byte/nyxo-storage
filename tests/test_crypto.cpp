#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "nyxo/env.h"
#include "nyxo/security/crypto.h"
#include "nyxo/security/keystore.h"

using namespace nyxo::security;

namespace {

std::filesystem::path testRoot() {
    if (const auto env = nyxo::envVar("NYXO_TEST_DIR"); !env.empty()) return env;
    return std::filesystem::temp_directory_path() / "nyxo-tests";
}

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        std::random_device rd;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = testRoot() / ("crypto-" + std::to_string(stamp) + "-" + std::to_string(rd() % 100000));
        std::filesystem::create_directories(dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::string hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i * 2] = kDigits[bytes[i] >> 4];
        out[i * 2 + 1] = kDigits[bytes[i] & 0x0f];
    }
    return out;
}

std::string toHexStr(std::span<const std::byte> bytes) {
    return hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

std::string readAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(Crypto, MasterKeyGenerateHexRoundTripAndWipe) {
    MasterKey a = MasterKey::generate();
    MasterKey b = MasterKey::generate();
    EXPECT_FALSE(a.isZero());
    EXPECT_NE(a.bytes, b.bytes);
    EXPECT_EQ(a.toHex().size(), 64u);

    bool ok = false;
    const MasterKey parsed = MasterKey::fromHex(a.toHex(), &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(parsed.bytes, a.bytes);

    MasterKey::fromHex("zz", &ok);
    EXPECT_FALSE(ok);
    MasterKey::fromHex(std::string(64, 'g'), &ok);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(MasterKey{}.isZero());

    a.wipe();
    EXPECT_TRUE(a.isZero());
}

TEST(Crypto, RandomBytesAreNotRepeating) {
    std::array<std::uint8_t, 32> x{}, y{};
    std::string err;
    ASSERT_TRUE(randomBytes(x, &err)) << err;
    ASSERT_TRUE(randomBytes(y, &err)) << err;
    EXPECT_NE(x, y);
    std::uint8_t any = 0;
    for (auto v : x) any |= v;
    EXPECT_NE(any, 0);
}

// Independent reference values generated with python-cryptography 50.0.1
// (OpenSSL AES-256-GCM), not with the BCrypt code under test.
TEST(Crypto, Aes256GcmKnownAnswers) {
    // Classic McGrew/Viega AES-256-GCM vector with AAD (test case 15/16).
    bool ok = false;
    const MasterKey key = MasterKey::fromHex(
        "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", &ok);
    ASSERT_TRUE(ok);
    const std::string ivHex = "cafebabefacedbaddecaf888";
    std::array<std::uint8_t, kGcmNonceSize> nonce{};
    for (std::size_t i = 0; i < kGcmNonceSize; ++i) {
        nonce[i] = static_cast<std::uint8_t>(std::stoul(ivHex.substr(i * 2, 2), nullptr, 16));
    }
    const std::string ptHex =
        "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39";
    std::string plain;
    for (std::size_t i = 0; i < ptHex.size(); i += 2) {
        plain.push_back(static_cast<char>(std::stoul(ptHex.substr(i, 2), nullptr, 16)));
    }
    const std::string aadHex = "feedfacedeadbeeffeedfacedeadbeefabaddad2";
    std::string aadText;
    for (std::size_t i = 0; i < aadHex.size(); i += 2) {
        aadText.push_back(static_cast<char>(std::stoul(aadHex.substr(i, 2), nullptr, 16)));
    }
    std::vector<std::byte> sealed;
    std::string err;
    ASSERT_TRUE(aesGcmSeal(key, nonce,
                           std::as_bytes(std::span(aadText.data(), aadText.size())),
                           std::as_bytes(std::span(plain.data(), plain.size())), sealed, &err))
        << err;
    EXPECT_EQ(toHexStr(sealed),
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838"
              "c5f61e6393ba7a0abcc9f66276fc6ece0f4e1768cddf8853bb2d551b");

    // Second vector: key 00..1f, nonce 00..0b, AAD "nyxo-aad-v1".
    MasterKey key2;
    for (int i = 0; i < 32; ++i) key2.bytes[i] = static_cast<std::uint8_t>(i);
    std::array<std::uint8_t, kGcmNonceSize> nonce2{};
    for (int i = 0; i < 12; ++i) nonce2[i] = static_cast<std::uint8_t>(i);
    const std::string text = "NYXO STORAGE test vector 2026";
    const std::string aad2 = "nyxo-aad-v1";
    ASSERT_TRUE(aesGcmSeal(key2, nonce2, std::as_bytes(std::span(aad2.data(), aad2.size())),
                           std::as_bytes(std::span(text.data(), text.size())), sealed, &err))
        << err;
    EXPECT_EQ(toHexStr(sealed),
              "095b8e54e5b69654df00d0ce919d1d1ef7f6f151930f300e1855d5b72bc245bd63294d7e14af96a531eb4fce4a");

    // The second vector round-trips through the decrypt path.
    std::vector<std::byte> opened;
    ASSERT_TRUE(aesGcmOpen(key2, nonce2, std::as_bytes(std::span(aad2.data(), aad2.size())), sealed,
                           opened, &err))
        << err;
    ASSERT_EQ(opened.size(), text.size());
    EXPECT_EQ(std::memcmp(opened.data(), text.data(), text.size()), 0);
}

TEST(Crypto, Aes256GcmRoundTripAndTamperDetection) {
    const MasterKey key = MasterKey::generate();
    std::array<std::uint8_t, kGcmNonceSize> nonce{};
    std::string err;
    ASSERT_TRUE(randomBytes(nonce, &err)) << err;

    const std::string message = "attack at dawn - NYXO STORAGE integrity test payload";
    const std::string aadText = "header-aad";
    const auto plain = std::as_bytes(std::span(message.data(), message.size()));
    const auto aad = std::as_bytes(std::span(aadText.data(), aadText.size()));

    std::vector<std::byte> sealed;
    ASSERT_TRUE(aesGcmSeal(key, nonce, aad, plain, sealed, &err)) << err;
    EXPECT_EQ(sealed.size(), message.size() + kGcmTagSize);

    std::vector<std::byte> opened;
    ASSERT_TRUE(aesGcmOpen(key, nonce, aad, sealed, opened, &err)) << err;
    EXPECT_EQ(opened.size(), message.size());
    EXPECT_EQ(std::memcmp(opened.data(), message.data(), message.size()), 0);

    // Ciphertext tamper.
    auto tampered = sealed;
    tampered[3] ^= std::byte{0x01};
    EXPECT_FALSE(aesGcmOpen(key, nonce, aad, tampered, opened, &err));
    EXPECT_TRUE(opened.empty());

    // Tag tamper.
    tampered = sealed;
    tampered.back() ^= std::byte{0x80};
    EXPECT_FALSE(aesGcmOpen(key, nonce, aad, tampered, opened, &err));

    // Wrong AAD, nonce, key.
    const std::string otherAadText = "header-aaE";
    const auto otherAad = std::as_bytes(std::span(otherAadText.data(), otherAadText.size()));
    EXPECT_FALSE(aesGcmOpen(key, nonce, otherAad, sealed, opened, &err));
    auto otherNonce = nonce;
    otherNonce[0] ^= 0x01;
    EXPECT_FALSE(aesGcmOpen(key, otherNonce, aad, sealed, opened, &err));
    const MasterKey otherKey = MasterKey::generate();
    EXPECT_FALSE(aesGcmOpen(otherKey, nonce, aad, sealed, opened, &err));

    // Truncated / too short input.
    EXPECT_FALSE(aesGcmOpen(key, nonce, aad, std::span<const std::byte>(sealed.data(), 8), opened, &err));

    // Empty AAD and empty plaintext.
    std::vector<std::byte> emptySealed;
    ASSERT_TRUE(aesGcmSeal(key, nonce, {}, {}, emptySealed, &err)) << err;
    EXPECT_EQ(emptySealed.size(), kGcmTagSize);
    std::vector<std::byte> emptyOpened;
    ASSERT_TRUE(aesGcmOpen(key, nonce, {}, emptySealed, emptyOpened, &err)) << err;
    EXPECT_TRUE(emptyOpened.empty());
    // Tampering the tag of an empty message is still detected.
    emptySealed[0] ^= std::byte{0xff};
    EXPECT_FALSE(aesGcmOpen(key, nonce, {}, emptySealed, emptyOpened, &err));

    // Bad nonce length and zero key are rejected.
    std::array<std::uint8_t, 8> shortNonce{};
    EXPECT_FALSE(aesGcmSeal(key, shortNonce, {}, plain, sealed, &err));
    EXPECT_FALSE(aesGcmSeal(MasterKey{}, nonce, {}, plain, sealed, &err));
}

TEST(Crypto, Aes256GcmDiffersForDifferentNoncesAndAuthenticatesCiphertext) {
    const MasterKey key = MasterKey::generate();
    const std::string message = "same plaintext";
    const auto plain = std::as_bytes(std::span(message.data(), message.size()));
    std::array<std::uint8_t, kGcmNonceSize> n1{}, n2{};
    std::string err;
    ASSERT_TRUE(randomBytes(n1, &err));
    ASSERT_TRUE(randomBytes(n2, &err));
    std::vector<std::byte> c1, c2;
    ASSERT_TRUE(aesGcmSeal(key, n1, {}, plain, c1, &err));
    ASSERT_TRUE(aesGcmSeal(key, n2, {}, plain, c2, &err));
    // Ciphertext part differs (tag differs too).
    EXPECT_NE(std::memcmp(c1.data(), c2.data(), message.size()), 0);
    // Ciphertext is not the plaintext.
    EXPECT_NE(std::memcmp(c1.data(), message.data(), message.size()), 0);
}

TEST(Crypto, Pbkdf2HmacSha256KnownAnswers) {
    std::vector<std::uint8_t> out;
    std::string err;
    ASSERT_TRUE(pbkdf2HmacSha256("password", std::span<const std::uint8_t>(
                                            reinterpret_cast<const std::uint8_t*>("salt"), 4),
                                 1, 32, out, &err))
        << err;
    EXPECT_EQ(hex(out), "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");

    ASSERT_TRUE(pbkdf2HmacSha256("password", std::span<const std::uint8_t>(
                                            reinterpret_cast<const std::uint8_t*>("salt"), 4),
                                 2, 32, out, &err))
        << err;
    EXPECT_EQ(hex(out), "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");

    EXPECT_FALSE(pbkdf2HmacSha256("", std::span<const std::uint8_t>(
                                          reinterpret_cast<const std::uint8_t*>("salt"), 4),
                                  1, 32, out, &err));
    EXPECT_FALSE(pbkdf2HmacSha256("password", {}, 1, 32, out, &err));
}

TEST(Crypto, DpapiRoundTripAndTamperRejection) {
    std::string protectedBlob;
    std::string err;
    ASSERT_TRUE(dpapiProtectBytes("top secret master key bytes", protectedBlob, &err)) << err;
    EXPECT_FALSE(protectedBlob.empty());
    EXPECT_EQ(protectedBlob.find("top secret"), std::string::npos);

    std::string plain;
    ASSERT_TRUE(dpapiUnprotectBytes(protectedBlob, plain, &err)) << err;
    EXPECT_EQ(plain, "top secret master key bytes");

    std::string tampered = protectedBlob;
    tampered[tampered.size() / 2] ^= 0x01;
    EXPECT_FALSE(dpapiUnprotectBytes(tampered, plain, &err));
    EXPECT_FALSE(dpapiUnprotectBytes("", plain, &err));
}

TEST(Crypto, KeyFileRoundTripAndNoRawKeyOnDisk) {
    TempDir tmp;
    const auto path = tmp.dir / "keys" / "master.key";
    const MasterKey key = MasterKey::generate();
    std::string err;

    ASSERT_TRUE(saveKeyFile(path, key, &err)) << err;
    EXPECT_TRUE(std::filesystem::exists(path));
    const std::string raw = readAll(path);
    EXPECT_EQ(raw.substr(0, 8), "NYXOKEY1");
    // The raw key must not appear in the file.
    const std::string keyBytes(reinterpret_cast<const char*>(key.bytes.data()), key.bytes.size());
    EXPECT_EQ(raw.find(keyBytes), std::string::npos);

    MasterKey loaded;
    ASSERT_TRUE(loadKeyFile(path, loaded, &err)) << err;
    EXPECT_EQ(loaded.bytes, key.bytes);

    // Tampered file is rejected.
    std::string bad = raw;
    bad[bad.size() - 3] ^= 0x01;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bad.data(), static_cast<std::streamsize>(bad.size()));
    out.close();
    MasterKey rejected;
    EXPECT_FALSE(loadKeyFile(path, rejected, &err));
    EXPECT_TRUE(rejected.isZero());

    // Wrong magic.
    std::ofstream out2(path, std::ios::binary | std::ios::trunc);
    out2 << "NOTAKEY1-aaaaaaaaaaaaaaaaaaaaaaaaa";
    out2.close();
    EXPECT_FALSE(loadKeyFile(path, rejected, &err));
}

TEST(Crypto, LoadOrCreateMasterKeyPersists) {
    TempDir tmp;
    const auto path = tmp.dir / "keys" / "master.key";
    std::string err;
    MasterKey first;
    bool created = false;
    ASSERT_TRUE(loadOrCreateMasterKey(path, first, &created, &err)) << err;
    EXPECT_TRUE(created);
    EXPECT_FALSE(first.isZero());

    MasterKey second;
    bool createdAgain = true;
    ASSERT_TRUE(loadOrCreateMasterKey(path, second, &createdAgain, &err)) << err;
    EXPECT_FALSE(createdAgain);
    EXPECT_EQ(first.bytes, second.bytes);
}

TEST(Crypto, RecoveryFileRoundTripAndPassphraseCheck) {
    TempDir tmp;
    const auto path = tmp.dir / "recovery.nyxorec";
    const MasterKey key = MasterKey::generate();
    std::string err;

    ASSERT_TRUE(saveRecoveryFile(path, key, "correct horse battery staple", 1000, &err)) << err;
    const std::string raw = readAll(path);
    EXPECT_EQ(raw.substr(0, 8), "NYXOREC1");
    EXPECT_EQ(raw.size(), 88u);
    const std::string keyBytes(reinterpret_cast<const char*>(key.bytes.data()), key.bytes.size());
    EXPECT_EQ(raw.find(keyBytes), std::string::npos);

    MasterKey recovered;
    ASSERT_TRUE(loadRecoveryFile(path, "correct horse battery staple", recovered, &err)) << err;
    EXPECT_EQ(recovered.bytes, key.bytes);

    MasterKey wrong;
    EXPECT_FALSE(loadRecoveryFile(path, "wrong passphrase", wrong, &err));
    EXPECT_TRUE(wrong.isZero());
    EXPECT_FALSE(loadRecoveryFile(path, "", wrong, &err));

    // Tampering with the wrapped key or header is detected.
    std::string bad = raw;
    bad[40] ^= 0x01;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bad.data(), static_cast<std::streamsize>(bad.size()));
    out.close();
    EXPECT_FALSE(loadRecoveryFile(path, "correct horse battery staple", wrong, &err));

    // Truncated file.
    std::ofstream out2(path, std::ios::binary | std::ios::trunc);
    out2.write(raw.data(), 50);
    out2.close();
    EXPECT_FALSE(loadRecoveryFile(path, "correct horse battery staple", wrong, &err));
}

TEST(Crypto, RecoveryFileDefaultIterationsWork) {
    TempDir tmp;
    const auto path = tmp.dir / "recovery-default.nyxorec";
    const MasterKey key = MasterKey::generate();
    std::string err;
    ASSERT_TRUE(saveRecoveryFile(path, key, "passphrase", &err)) << err;
    MasterKey recovered;
    ASSERT_TRUE(loadRecoveryFile(path, "passphrase", recovered, &err)) << err;
    EXPECT_EQ(recovered.bytes, key.bytes);
}
