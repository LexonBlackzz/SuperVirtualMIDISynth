#ifndef SVMS_CONFIGURATOR_CONFIGURATORAPP_H
#define SVMS_CONFIGURATOR_CONFIGURATORAPP_H

#include "configurator/ConfigDocument.h"
#include "configurator/WasapiDevices.h"
#include "configurator/EasterEggs.h"
#include "configurator/UpdateService.h"
#include "configurator/PageOffline.h"
#include "configurator/PageLiveRecording.h"
#include "configurator/Platform.h"
#include "configurator/DriverLink.h"
#include "configurator/SettingsRegistry.h"
#include "imgui.h"
#include "configurator/LiveParam.h"
#include "configurator/LogoScope.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>


struct ImGuiContext;


namespace svms::cfg {

class ConfiguratorApp {
public:
    ConfiguratorApp() = default;
    ~ConfiguratorApp() = default;

    bool Initialize(int argc, char** argv);
    void Shutdown();
    bool PumpMessages();
    bool IsMinimized() const;
    void WaitForEvent();
    void SetWindowTitle(const wchar_t* title);
    void RenderFrame();

    bool IsRunning() const { return running_; }

    const wchar_t* LastInitError() const { return lastInitError_.c_str(); }

    void SetLiveFloat(LiveParam type, float value);
    void SetLiveBool(LiveParam type, bool value);
    void SetLiveChannelLimiter(bool enabled, float threshold, float releaseMs);
    void SendPendingChannelLimiter();
    // The 3D stage page pushes its settings here every frame; a change goes to the driver as SetStage parts.
    void SetLiveStage(const ConfigValues& values);
    void SendPendingStage();
    void SetLiveMaxVoices(uint32_t value);
    void SetLiveLimiterAlgorithm(uint32_t value);

    // Starts the top bar's "Applied live" chip (any live send).
    void NoteLiveChange();
    void Navigate(NavPage page);
    // Name of the process using SVMS ("PID n" when it cannot be resolved).
    std::string ConnectedAppName();
    void ShowToast(const std::string& message, float seconds = 2.2f);

private:

    bool CreateImGui();
    void RecreateFonts(float scale, bool rendererBackendInitialized);

    void DrawTopBar();
    void DrawCoreSwitch();   // Home header: v3 / v4, with a confirmation
    void DrawSidebar();
    void DrawSearchResults();
    void DrawSaveBar(ImVec2 areaMin, ImVec2 areaMax);
    void DrawPageContent();
    void DrawToastOverlay(ImVec2 areaMin, ImVec2 areaMax);
    void HandleKeyboardShortcuts();
    void JumpTo(const SettingDef& def);
    void SaveConfig();
    void DrawCloseConfirm();

    std::unique_ptr<Platform> platform_;
    bool running_ = false;
    bool dirty_ = false;


    int windowWidth_ = 1180;
    int windowHeight_ = 760;
    float dpiScale_ = 1.0f;
    float appliedUiMul_ = 1.0f;

    bool shutdownDone_ = false;
    std::wstring lastInitError_;
    std::vector<unsigned char> fontData_;
    std::vector<unsigned char> monoFontData_;

    NavPage page_ = NavPage::Home;
    bool pageEntered_ = true;
    bool tourChecked_ = false;
    char search_[128] = {};
    bool searchActive_ = false;
    bool resultsHovered_ = false;
    bool searchEscaped_ = false;
    ImVec2 searchMin_{}, searchMax_{};
    double liveChipTime_ = -10.0;
    double toastStart_ = -10.0;
    std::string toastShown_;
    float outL_ = 0.0f, outR_ = 0.0f;
    uint32_t appNamePid_ = 0;
    std::string appName_;
    std::string effectsPanel_ = "reverb";   // chain selection (Phase 3)

    ConfigDocument config_;
    EasterEggState easterEggs_;
    UpdateService updateService_;
    OfflineRendererPage offlineRendererPage_;
    LiveRecordingPage liveRecordingPage_;
    bool showMegaFuckerPopup_ = false;

    svms::EngineLink rlClient_;
    SVMS_TelemetryV3 rlTelemetry_{};
    bool rlConnected_ = false;
    SVMS_OutputScope rlScope_{};
    LogoScope logoScope_;
    float rlPollTimer_ = 0.0f;
    static constexpr float kRlPollInterval = 1.0f / 30.0f;

    SVMS_LiveParams workingLive_{sizeof(SVMS_LiveParams), SVMS_STRUCT_VERSION_1};
    uint32_t pendingLiveMask_ = 0;
    // Coalesced SetChannelLimiter command (dedicated wire command because
    // SVMS_LiveParams has no channel limiter fields).
    bool pendingChannelLimiter_ = false;
    float pendingChannelLimiterValues_[3] = {};
    std::vector<uint32_t> stagePartIds_;       // the SetStage part number of each of stageParts_
    std::vector<std::string> stageParts_;      // last settings handed to the driver, or waiting to be
    bool pendingStage_ = false;
    bool stageUnsupported_ = false;
    float stageTimer_ = 0.0f;
    float rlFlushTimer_ = 0.0f;
    // Live controls are coalesced only across extremely fast UI frames. At
    // 60/120/144 Hz this means a change is eligible immediately on the frame
    // that produced it, rather than sitting in the old quarter-second queue.
    static constexpr float kRlFlushInterval = 1.0f / 240.0f;
    static constexpr uint32_t kRlLiveCommandTimeoutMs = 50u;
    uint32_t rlFailedFlushes_ = 0;
    float rlRetryBackoff_ = 0.0f;

    float rlReconnectTimer_ = 0.0f;
    static constexpr float kRlReconnectInterval = 3.0f;
    bool rlAutoReconnect_ = true;
    uint32_t rlLastKnownPid_ = 0;

    bool TryAutoDiscoverDriver();
    void OnConnected();

    void PollRuntimeLink();
    void FlushLiveChanges();
    void SeedWorkingLive();
    void PushAllLiveParams();
    void AdoptEngineLiveState();

    std::string statusMessage_;
    float toastTimer_ = 0.0f;
    std::string toastMessage_;
};

} // namespace svms::cfg

#endif
