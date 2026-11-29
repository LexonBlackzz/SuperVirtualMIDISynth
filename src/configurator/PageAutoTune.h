#ifndef SVMS_CONFIGURATOR_PAGEAUTOTUNE_H
#define SVMS_CONFIGURATOR_PAGEAUTOTUNE_H

namespace svms::cfg {

class ConfigDocument;

// Tools > Auto-tune: measures this computer with a downloaded player and offers
// the fastest performance settings (Windows only).
void DrawAutoTunePage(ConfigDocument& doc);
// Deletes folders a crashed auto-tune run left behind (call once at start).
void CleanUpAutoTune();
// Stops a running test (call before the window closes).
void ShutdownAutoTune();

} // namespace svms::cfg

#endif
