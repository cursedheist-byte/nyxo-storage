// Tests for startup prerequisite detection.
//
// The detector is the only thing standing between a fresh Windows install and
// a window whose every button fails, so its honesty is tested rather than
// assumed: a satisfied machine must never be reported as missing (that would
// block a working PC), and a missing one must never be reported as fine.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "nyxo/app/prerequisites.h"

using namespace nyxo::app;

namespace {

const Prerequisite* find(const std::vector<Prerequisite>& list, PrerequisiteId id) {
    for (const auto& p : list) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

}  // namespace

TEST(Prerequisites, EveryReportedItemIsFullyDescribed) {
    const auto found = detectPrerequisites();
    ASSERT_FALSE(found.empty());
    for (const auto& p : found) {
        // A dialog that names a package but not what breaks without it is the
        // kind of vague error this gate exists to replace.
        EXPECT_FALSE(p.name.empty());
        EXPECT_FALSE(p.consequence.empty());
        EXPECT_FALSE(p.required.empty());
        // Nothing may be installed without a source.
        if (p.state == PrerequisiteState::Missing || p.state == PrerequisiteState::Outdated) {
            EXPECT_FALSE(p.downloadUrl.empty()) << "no way to obtain " << p.name;
            EXPECT_TRUE(p.requiresElevation) << p.name << " claims it needs no elevation";
        }
        // Detection must explain itself, present or not.
        EXPECT_FALSE(p.detail.empty()) << p.name << " reported no evidence";
    }
}

TEST(Prerequisites, ReportsTheTwoKnownRequirements) {
    const auto found = detectPrerequisites();
    EXPECT_NE(nullptr, find(found, PrerequisiteId::VisualCppRuntime));
    EXPECT_NE(nullptr, find(found, PrerequisiteId::WinFspDriver));
}

TEST(Prerequisites, InstalledThingsAreDetectedAsInstalled) {
    // This build machine has both. A detector that cannot see them would show
    // the setup dialog on every launch of a perfectly good machine.
    const auto found = detectPrerequisites();
    for (const auto& p : found) {
        EXPECT_NE(PrerequisiteState::Unknown, p.state)
            << p.name << ": " << p.detail;
    }
    const auto* vc = find(found, PrerequisiteId::VisualCppRuntime);
    ASSERT_NE(nullptr, vc);
    EXPECT_EQ(PrerequisiteState::Satisfied, vc->state) << vc->detail;
    const auto* fsp = find(found, PrerequisiteId::WinFspDriver);
    ASSERT_NE(nullptr, fsp);
    EXPECT_EQ(PrerequisiteState::Satisfied, fsp->state) << fsp->detail;
}

TEST(Prerequisites, AllSatisfiedAgreesWithTheItems) {
    const auto found = detectPrerequisites();
    bool anyProblem = false;
    for (const auto& p : found) {
        if (p.state == PrerequisiteState::Missing || p.state == PrerequisiteState::Outdated) {
            anyProblem = true;
        }
    }
    EXPECT_EQ(!anyProblem, allSatisfied(found));
}

TEST(Prerequisites, UnknownIsNotTreatedAsBroken) {
    // A registry the app may not read is not proof the software is absent;
    // refusing to start on a doubt would make a locked-down machine unusable.
    std::vector<Prerequisite> list(1);
    list[0].name = "x";
    list[0].state = PrerequisiteState::Unknown;
    EXPECT_TRUE(allSatisfied(list));

    list[0].state = PrerequisiteState::Missing;
    EXPECT_FALSE(allSatisfied(list));
    EXPECT_NE(std::string::npos, summarise(list).find("1 requirement needs"));
}

TEST(Prerequisites, SummaryCountsOnlyRealProblems) {
    std::vector<Prerequisite> list(3);
    list[0].state = PrerequisiteState::Satisfied;
    list[1].state = PrerequisiteState::Outdated;
    list[2].state = PrerequisiteState::Unknown;
    EXPECT_EQ("1 requirement needs attention", summarise(list));
    EXPECT_EQ("all requirements are present", summarise({}));
}

TEST(Prerequisites, BundledRuntimeIsCheckedBesideTheExecutable) {
    std::string dir = executableDirectory();
    ASSERT_FALSE(dir.empty());
    // The test binary lives with the app, so the DLL set is the real one.
    const auto files = checkBundledRuntime();
    ASSERT_FALSE(files.empty());
    for (const auto& f : files) {
        EXPECT_FALSE(f.name.empty());
        EXPECT_FALSE(f.detail.empty());
    }
}
