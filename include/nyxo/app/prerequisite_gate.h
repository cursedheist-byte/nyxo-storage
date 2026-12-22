#pragma once

// Prerequisite gate: the one check that runs before the normal window.
//
// Callers do not branch on individual prerequisites: runPrerequisiteGate()
// shows nothing and returns true on a complete machine, and otherwise explains
// what is missing and installs it before returning. It needs a live
// QApplication because the installer progress is a dialog, so it is only
// referenced by the GUI build (the CLI reports the same facts through
// `nyxo service`).

#include <string>
#include <vector>

#include "nyxo/app/prerequisites.h"

namespace nyxo::app {

// True when every prerequisite is present. Read-only; safe anywhere.
// When details is non-null it receives the full report for display.
bool prerequisitesReady(std::vector<Prerequisite>* details);

// Runs the gate. Returns true when the app may continue (everything present,
// or the user installed what was missing), false when the user quit.
bool runPrerequisiteGate();

// Renders the "something is missing" variant of the gate and optionally saves a
// screenshot, returning whether it rendered. Used by --prerequisite-preview so
// the screen a fresh PC shows can be checked without breaking a working
// installation.
bool runPrerequisiteGatePreview(const std::string& screenshotPath);

}  // namespace nyxo::app
