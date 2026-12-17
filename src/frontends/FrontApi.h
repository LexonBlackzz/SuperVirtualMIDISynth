#ifndef SVMS_FRONTENDS_FRONTAPI_H
#define SVMS_FRONTENDS_FRONTAPI_H

// Session state shared by the SVMS API front end (FrontApi.cpp) and the
// driver code that serves settings, metrics and actions.

#include "include/svmsapi.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <set>
#include <string>
#include <vector>

namespace svms::api {

struct ApiSession {
    uint32_t kind = 0;          // SVMS_OPEN_*
    SVMS_Interface table{};     // the legacy table this session runs on
    SVMS_Session inner = 0;     // its session in that table
    // Offline sessions: their own settings (nested config.json layout),
    // timed events waiting for SVMS_Render, and the render clock.
    nlohmann::json settings = nlohmann::json::object();
    std::set<std::string> pendingRestart;  // keys stored for the next restart
    struct Pending {
        uint64_t frame;
        uint32_t message;
    };
    std::vector<Pending> pending;
    uint64_t renderedFrames = 0;
    uint32_t sampleRate = 0;
    uint32_t maxBlockFrames = 0;
    std::mutex mutex;
};

std::shared_ptr<ApiSession> FindApiSession(SVMS_Session handle);

// Copies text into a caller buffer with the API's size convention.
SVMS_Result CopyText(const std::string& text, char* out, uint32_t* inoutBytes);

// Settings-document requests to a host in another process (RemoteClient.cpp).
// The numbers are the wire's RLDocumentOp.
enum class RemoteOp : uint32_t { Get = 1, Set = 2, Save = 3, Run = 4, Schema = 5, Metrics = 6 };
SVMS_Result RemoteDocument(SVMS_Session session, uint32_t op, const std::string& name,
                           const std::string& request, std::string& response,
                           uint32_t& result, uint32_t timeoutMs = 0);
std::string RemoteHostCore(uint32_t pid);

} // namespace svms::api

#endif
