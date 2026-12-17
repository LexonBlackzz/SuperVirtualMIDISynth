// The RuntimeLink document mailbox inside one process: a host on its control
// thread and clients that attach to it by PID.
#include "driver/RuntimeLink.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

// "slow" answers after 1.5 s with a long text; anything else echoes its
// request, so a request overwritten by an earlier answer shows.
uint32_t Handler(uint32_t, const std::string& name, const std::string& request,
                 std::string& response) {
    if (name == "slow") {
        Sleep(1500);
        response.assign(64, 'X');
    } else {
        response = request;
    }
    return 0u;
}

// A client that gave up on a slow request must not let the next request be
// overwritten by that request's late answer.
void LateAnswerKeepsNextRequest() {
    using Status = svms::RuntimeLinkClientV3::DocumentStatus;
    std::string response;
    uint32_t result = 99u;
    svms::RuntimeLinkClientV3 first, second;
    CHECK(first.Open(GetCurrentProcessId()));
    CHECK(second.Open(GetCurrentProcessId()));
    CHECK(first.SendDocument(1u, "slow", "", response, result, 200u) == Status::Busy);
    const Status status = second.SendDocument(1u, "echo", "hello", response, result, 5000u);
    CHECK(status == Status::Done);
    CHECK(response == "hello");
}

// A front end that closes the engine joins the link thread while inside the
// gate; a restart running on that thread must still get the gate closed.
void ShutdownStepsOutOfTheGate() {
    std::atomic<bool> closed{false};
    std::thread restart;
    {
        SVMS_ENGINE_ENTER_WAIT();
        svms::EngineStepOut out;
        restart = std::thread([&] {
            if (svms::CloseEngineGate()) {
                closed.store(true);
                svms::OpenEngineGate();
            }
        });
        for (int i = 0; i < 300 && !closed.load(); ++i) Sleep(10);
        CHECK(closed.load());
    }
    restart.join();
    // Back inside after the step: a new restart waits for this thread again.
    std::atomic<bool> second{false};
    std::thread again;
    {
        svms::EngineUse use(true);
        { svms::EngineStepOut out; }
        again = std::thread([&] {
            if (svms::CloseEngineGate()) {
                second.store(true);
                svms::OpenEngineGate();
            }
        });
        Sleep(100);
        CHECK(!second.load());
    }
    again.join();
    CHECK(second.load());
}

} // namespace

int main() {
    svms::g_runtimeDocumentHandler.store(&Handler);
    svms::RuntimeLinkDriver host;
    if (!host.Initialize() ||
        !host.StartControlThread([] { return svms::RuntimeLinkTelemetryV2{}; },
                                 [](const svms::RuntimeLinkCommandV2&, char*) {
                                     return svms::RLResult::Ok;
                                 })) {
        std::puts("FAIL: no host");
        return 1;
    }
    LateAnswerKeepsNextRequest();
    ShutdownStepsOutOfTheGate();
    host.Shutdown();
    if (g_failures) return 1;
    std::puts("OK");
    return 0;
}
