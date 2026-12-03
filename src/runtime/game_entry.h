#pragma once

#include "runtime.h"
#include <string>
#include <vector>

namespace gbarecomp {

// A title declares its data and installs its own hooks. Process startup,
// argument routing, launcher and runtime lifetime belong to the engine.
struct GameEntry {
    void (*configure)(RunOptions&, bool mobile) = nullptr;
    // Return -1 to continue, or a process exit code after handling an option.
    int (*prepare_arguments)(std::vector<std::string>&, RunOptions&, bool mobile) = nullptr;
};

GameEntry game_entry();

} // namespace gbarecomp
