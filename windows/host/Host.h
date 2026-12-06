#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
namespace tv {
// Explicit fixture options are honored only by serve(test=true).
struct HostTestOptions {
    int port = 0;
    std::filesystem::path webDirOverride;
    std::filesystem::path transferDirectory;
    std::function<void(int)> listening;
};
void serve(bool test, std::atomic_bool& quitting, void* fixtureWindow = nullptr, const char* testOutput = nullptr,
           const HostTestOptions* options = nullptr);
}
