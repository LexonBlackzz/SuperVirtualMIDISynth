#include "configurator/PageExperimental.h"
#include "configurator/ConfigDocument.h"
#include "configurator/DriverLink.h"
#include "configurator/ModernWidgets.h"
#include "configurator/Theme.h"
#include "configurator/Widgets.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "render/GpuDevices.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

namespace svms::cfg {

namespace {

// Budget steps, percent of the voice limit per block (0 = off).  A value that
// came from the config file and is not a step shows the nearest one; nothing
// changes until a step is clicked.
constexpr uint32_t kBudgetSteps[] = {0u, 100u, 200u, 400u, 800u};

int NearestBudgetStep(uint32_t percent) {
    int best = 0;
    uint32_t bestDistance = UINT32_MAX;
    for (int i = 0; i < static_cast<int>(std::size(kBudgetSteps)); ++i) {
        const uint32_t d = percent > kBudgetSteps[i] ? percent - kBudgetSteps[i]
                                                     : kBudgetSteps[i] - percent;
        if (d < bestDistance) {
            bestDistance = d;
            best = i;
        }
    }
    return best;
}

// A restart-only toggle row (the ↻ mark comes from the registry).
void ToggleRow(ConfigDocument& doc, const char* anchor, const char* title, const char* desc, bool* value,
               const ui::ChipDef* chip) {
    const float s = ui::Scale();
    ui::BeginRow(anchor, title, desc, ImVec2(46.0f * s, 28.0f * s), chip, chip ? 1 : 0);
    if (ui::Toggle(anchor, value)) doc.MarkDirty();
    ui::EndRow();
}

// Which GPU the Vulkan or CUDA stage runs on.  The list is the driver's, in the
// engine's own order, read once per API (loading a driver takes a moment).
void DeviceRow(ConfigDocument& doc, ConfigValues& w) {
    static uint32_t listedApi = UINT32_MAX;
    static std::vector<std::string> names;
    if (listedApi != w.gpuApi) {
        listedApi = w.gpuApi;
        names = gpu::ListDevices(w.gpuApi);
    }
    std::vector<std::string> shown = names;
    if (w.gpuDevice >= shown.size())
        shown.push_back(shown.empty() ? std::string("No device found")
                                      : "Device " + std::to_string(w.gpuDevice) + " (not found)");
    std::vector<const char*> items;
    for (const std::string& name : shown) items.push_back(name.c_str());
    int sel = static_cast<int>((std::min)(w.gpuDevice, static_cast<uint32_t>(shown.size() - 1u)));
    const float width = 260.0f * ui::Scale();
    ui::BeginRow("gpuDevice", "GPU device", "Laptops: pick the discrete GPU, not the integrated one.",
                 ImVec2(width, 38.0f * ui::Scale()));
    if (ui::Select("##gpudevice", &sel, items.data(), static_cast<int>(items.size()), width) &&
        sel < static_cast<int>(names.size()) && static_cast<uint32_t>(sel) != w.gpuDevice) {
        w.gpuDevice = static_cast<uint32_t>(sel);
        doc.MarkDirty();
    }
    ui::EndRow();
}

} // namespace

void DrawExperimentalPage(ConfigDocument& doc) {
    ConfigValues& w = doc.Working();
    const ui::ChipDef changes = {"Changes the sound", ui::ChipKind::Bad};
    const ui::ChipDef same = {"Same sound", ui::ChipKind::Ok};
    ui::BeginCard("##experimental");
    {
        static const char* labels[2] = {"v3", "v4"};
        ui::BeginRow("synthCore", "Synth core",
                     "v4 is a newer, shorter core with no voice ceiling. Use at your own risk: "
                     "no GPU rendering, per-key cap or ghost budget yet.",
                     ui::SegmentedSize(labels, 2), &changes, 1);
        int idx = w.v4Core ? 1 : 0;
        if (ui::Segmented("##synthcore", &idx, labels, 2)) {
            w.v4Core = idx == 1;
            doc.MarkDirty();
        }
        ui::EndRow();
    }
    {
        static const char* labels[5] = {"Off", "100%", "200%", "400%", "800%"};
        ui::BeginRow("bulkAdmission", "Bulk note admission",
                     "In very dense blocks, only the loudest notes start. Lower is lighter and darker.",
                     ui::SegmentedSize(labels, 5), &changes, 1);
        int idx = NearestBudgetStep(w.bulkAdmissionPercent);
        if (ui::Segmented("##bulkadmission", &idx, labels, 5)) {
            w.bulkAdmissionPercent = kBudgetSteps[idx];
            doc.MarkDirty();
            SendLiveCommand(SVMS_COMMAND_SET_BULK_ADMISSION, w.bulkAdmissionPercent);
        }
        ui::EndRow();
    }
    ToggleRow(doc, "sampledSteal", "Sampled voice stealing",
              "Steals the quietest voices from a rotating window of the pool. Cleaner when dense. From SSV2 by Savrien.",
              &w.sampledSteal, &changes);
    ToggleRow(doc, "dropZeroLife", "Drop instant-steal blips", "Skips voices stolen the moment they start.",
              &w.dropZeroLifeVictims, &changes);
    {
        static const char* labels[6] = {"Off", "Auto", "OpenGL", "Vulkan", "D3D11", "CUDA"};
        int idx = static_cast<int>((std::min)(5u, w.gpuApi));
        const bool picksDevice = w.gpuApi == 3u || w.gpuApi == 5u;
        const char* desc = w.gpuApi == 1u || w.gpuApi == 2u
            ? "OpenGL runs on the GPU Windows gives the app. Use Vulkan or CUDA to pick one."
            : "Sustained voices render on the GPU. No D3D11 yet.";
        ui::BeginRow("gpuStage", "GPU rendering", desc, ui::SegmentedSize(labels, 6));
        if (ui::Segmented("##gpustage", &idx, labels, 6)) {
            w.gpuApi = static_cast<uint32_t>(idx);
            doc.MarkDirty();
        }
        ui::EndRow();
        if (picksDevice) DeviceRow(doc, w);
    }
    ToggleRow(doc, "launchStaging", "Staged note launches (always)", "Lighter planning on huge files.",
              &w.launchStaging, &same);
    ToggleRow(doc, "launchStagingAuto", "Staged launches for large pools", "Turns staged launches on at 1,024 voices and up.",
              &w.launchStagingAuto, &same);
    ui::EndCard();
}

} // namespace svms::cfg
