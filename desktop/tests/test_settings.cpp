// Tests for the persistent user settings file.

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "nyxo/app/settings.h"

using namespace nyxo::app;

namespace {

std::filesystem::path tempSettingsPath() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::random_device rd;
    return std::filesystem::temp_directory_path() /
           ("nyxo-settings-" + std::to_string(stamp) + "-" + std::to_string(rd() % 10000) + ".ini");
}

}  // namespace

TEST(Settings, MissingFileYieldsDefaults) {
    SettingsStore store(tempSettingsPath());
    const UserSettings s = store.load();  // must not create or throw
    EXPECT_EQ(s.driveLetter, "N:");
    EXPECT_FALSE(s.autoMount);
    EXPECT_EQ(s.ramCacheBytes, 64ull * 1024ull * 1024ull);
    EXPECT_EQ(s.uploadConcurrency, 2u);
}

TEST(Settings, RoundTripsAllFields) {
    const auto path = tempSettingsPath();
    SettingsStore store(path);
    UserSettings in;
    in.driveLetter = "Q:";
    in.autoMount = true;
    in.ramCacheBytes = 256ull * 1024ull * 1024ull;
    in.uploadConcurrency = 5;

    std::string error;
    ASSERT_TRUE(store.save(in, &error)) << error;
    const UserSettings out = store.load();
    EXPECT_EQ(out.driveLetter, "Q:");
    EXPECT_TRUE(out.autoMount);
    EXPECT_EQ(out.ramCacheBytes, 256ull * 1024ull * 1024ull);
    EXPECT_EQ(out.uploadConcurrency, 5u);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// A corrupted or hand-edited file must never stop the app from starting: the
// bad values fall back to defaults and the rest are still honoured.
TEST(Settings, MalformedValuesFallBackToDefaults) {
    const auto path = tempSettingsPath();
    {
        std::ofstream out(path);
        out << "# comment\n";
        out << "driveLetter=R:\n";
        out << "autoMount=1\n";
        out << "ramCacheBytes=not-a-number\n";
        out << "uploadConcurrency=999\n";
        out << "garbage without equals sign\n";
    }
    SettingsStore store(path);
    const UserSettings s = store.load();
    EXPECT_EQ(s.driveLetter, "R:");
    EXPECT_TRUE(s.autoMount);
    EXPECT_EQ(s.ramCacheBytes, 64ull * 1024ull * 1024ull);  // default
    EXPECT_EQ(s.uploadConcurrency, 8u);                    // clamped to the maximum

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(Settings, SaveCreatesParentDirectoryAndOverwrites) {
    const auto path = tempSettingsPath() / "nested" / "settings.ini";
    SettingsStore store(path);
    UserSettings s;
    std::string error;
    ASSERT_TRUE(store.save(s, &error)) << error;
    EXPECT_TRUE(std::filesystem::exists(path));

    s.autoMount = true;
    s.driveLetter = "P:";
    ASSERT_TRUE(store.save(s, &error)) << error;
    const UserSettings out = store.load();
    EXPECT_TRUE(out.autoMount);
    EXPECT_EQ(out.driveLetter, "P:");

    std::error_code ec;
    std::filesystem::remove_all(path.parent_path().parent_path(), ec);
}
