#pragma once

#include <string>

namespace chaos {

struct AutostartState {
    bool checked = false;
};

bool QueryAutostartState(AutostartState& state, std::wstring& errorOut);
bool SetAutostartEnabled(bool enabled, std::wstring& errorOut);

} // namespace chaos
