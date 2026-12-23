#pragma once

// Startup prerequisite detection and repair.
//
// NYXO STORAGE needs three things from the machine beyond its own folder:
//
//   * the Microsoft Visual C++ 2015-2022 x64 runtime (msvcp140.dll,
//     vcruntime140.dll, vcruntime140_1.dll), which every MSVC build links;
//   * the WinFsp 2.x driver, which provides the filesystem host service the
//     drive mounts into;
//   * its own runtime DLLs beside the executable (Qt, TDLib, WinFsp import).
//
// The first two are machine-wide installs, so they are checked *before* the
// normal UI starts. When something is missing the app explains what it is and
// offers one button that installs everything, then continues as if the missing
// piece had always been there. Nothing is asked when the machine is complete.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace nyxo::app {

enum class PrerequisiteId : std::uint8_t {
    VisualCppRuntime = 0,
    WinFspDriver,
};

enum class PrerequisiteState : std::uint8_t {
    Satisfied = 0,
    Missing,
    // Installed, but the installed version is older than the minimum this
    // build was compiled against. Treated as Missing for repair purposes.
    Outdated,
    // Could not be determined (a permission problem reading the registry, for
    // example). Reported honestly instead of pretending it is fine.
    Unknown,
};

struct Prerequisite {
    PrerequisiteId id = PrerequisiteId::VisualCppRuntime;
    // Short human name, e.g. "Microsoft Visual C++ Runtime".
    std::string name;
    // One sentence explaining the consequence of it being missing, written for
    // someone who does not know what a runtime or a driver is.
    std::string consequence;
    PrerequisiteState state = PrerequisiteState::Unknown;
    // What was actually observed: the installed version, or why detection
    // failed. Shown in the details so the report is never a bare "missing".
    std::string detail;
    // Minimum version this build requires.
    std::string required;
    // Official installer location. Empty when there is no automatic route for
    // this prerequisite on this machine.
    std::string downloadUrl;
    // True when installing needs an administrator token. The UI has to say so,
    // and the install step has to elevate, before the user is surprised by UAC.
    bool requiresElevation = false;
};

// Detects every prerequisite. Read-only; never installs or changes anything.
// Safe to call before the GUI exists (it is also used by `nyxo service`).
std::vector<Prerequisite> detectPrerequisites();

// True when every prerequisite is Satisfied (or at worst Unknown-but-usable:
// see allSatisfied()).
bool allSatisfied(const std::vector<Prerequisite>& prerequisites);

// One-line summary such as "2 of 3 requirements need attention".
std::string summarise(const std::vector<Prerequisite>& prerequisites);

// Progress reporting for the installer. `fraction` is 0..1 or negative when the
// step cannot report a meaningful proportion (say, while a UAC prompt is open).
struct InstallProgress {
    std::string step;      // human description of the current action
    double fraction = -1;  // -1 = indeterminate
};

using InstallProgressFn = std::function<void(const InstallProgress&)>;

struct InstallResult {
    bool ok = false;
    // Names of prerequisites that were installed (or already present).
    std::vector<std::string> installed;
    // Names that could not be installed, with the reason.
    std::vector<std::string> failed;
    std::string error;  // first failure, for a single-line message
    // True when the user dismissed an elevation prompt: a retry is pointless
    // until they are willing to allow it, so the UI must not nag in a loop.
    bool elevatedDeclined = false;
};

// Installs everything missing. Must be called from a thread other than the UI
// thread because it downloads and runs installers.
InstallResult installMissing(const std::vector<Prerequisite>& prerequisites,
                             const InstallProgressFn& progress);

// Verifies the DLLs that must sit beside nyxo.exe. Unlike the machine-wide
// prerequisites these are part of the application folder, so "missing" means a
// broken or partial download rather than something to install.
struct RuntimeFile {
    std::string name;
    bool present = false;
    std::string detail;
};
std::vector<RuntimeFile> checkBundledRuntime();

// Absolute path of the directory containing the running executable.
std::string executableDirectory();

}  // namespace nyxo::app
