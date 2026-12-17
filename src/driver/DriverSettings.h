#ifndef SVMS_DRIVER_DRIVERSETTINGS_H
#define SVMS_DRIVER_DRIVERSETTINGS_H

// Settings by config.json key on the process engine (the SVMS API's shared
// sessions). Every call returns an SVMS_Result code.

#include <cstdint>
#include <string>
#include <vector>

namespace svms {

uint32_t EngineGetSetting(const std::string& key, std::string& valueJson);
// Live keys apply at once; restart keys are kept and reported RESTART_REQUIRED.
uint32_t EngineSetSetting(const std::string& key, const std::string& valueJson);
// Writes the keys set since the last save into config.json; others stay as they are.
uint32_t EngineSaveSettings();
// Rebuilds the engine with the keys waiting for a restart. Soft refuses
// (RESTART_REQUIRED, nothing touched) when one of them needs a hard restart,
// naming it in needHard; hard applies them all. Front-end sessions, KDMAPI
// streams and open WinMM handles stay; sounding notes stop.
uint32_t EngineRestart(bool hard, std::vector<std::string>& applied,
                       std::vector<std::string>& needHard);
// The session the API front end uses inside the host process to serve
// clients in other processes. It owns nothing: the engine lives as long as
// the host's own front ends keep it.
inline constexpr uint64_t kEngineHostSession = 0xFFFFFFFF00000000ull;
// "v3" or "v4": the core the process engine runs; "" when it is not running.
std::string EngineRunningCore();
// The engine shut down: the next call reads its settings afresh.
void ForgetEngineSettings();

} // namespace svms

#endif
