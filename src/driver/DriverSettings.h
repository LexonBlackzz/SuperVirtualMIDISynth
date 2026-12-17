#ifndef SVMS_DRIVER_DRIVERSETTINGS_H
#define SVMS_DRIVER_DRIVERSETTINGS_H

// Settings by config.json key on the process engine (the SVMS API's shared
// sessions). Every call returns an SVMS_Result code.

#include <cstdint>
#include <string>

namespace svms {

uint32_t EngineGetSetting(const std::string& key, std::string& valueJson);
// Live keys apply at once; restart keys are kept and reported RESTART_REQUIRED.
uint32_t EngineSetSetting(const std::string& key, const std::string& valueJson);
// Writes the keys set since the last save into config.json; others stay as they are.
uint32_t EngineSaveSettings();
// "v3" or "v4": the core the process engine runs; "" when it is not running.
std::string EngineRunningCore();
// The engine shut down: the next call reads its settings afresh.
void ForgetEngineSettings();

} // namespace svms

#endif
