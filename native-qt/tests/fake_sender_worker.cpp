#include "versus/sender/sender_worker_protocol.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace versus::sender;

namespace {

void emitEvent(const SenderEvent &ev)
{
    std::cout << encodeSenderEvent(ev) << "\n" << std::flush;
}

std::string argValue(int argc, char *argv[], const std::string &prefix)
{
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a.rfind(prefix, 0) == 0) {
            return a.substr(prefix.size());
        }
    }
    return {};
}

}  // namespace

int main(int argc, char *argv[])
{
    const std::string mode = argValue(argc, argv, "--mode=");
    const std::string markerPath = argValue(argc, argv, "--marker=");

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto cmd = decodeSenderCommand(line);
        if (!cmd.has_value()) {
            continue;
        }
        switch (cmd->kind) {
            case SenderCommandKind::Start: {
                if (!cmd->start.logPath.empty()) {
                    std::filesystem::create_directories(
                        std::filesystem::path(cmd->start.logPath).parent_path());
                    std::ofstream logOut(cmd->start.logPath, std::ios::app);
                    logOut << "[fake_sender_worker] slot=" << cmd->start.slot << " mode=" << mode
                           << "\n";
                }

                {
                    SenderEvent ev;
                    ev.kind = SenderEventKind::State;
                    ev.state = "starting";
                    ev.detail = "fake starting";
                    emitEvent(ev);
                }

                if (mode == "clean-fail") {
                    SenderEvent ev;
                    ev.kind = SenderEventKind::State;
                    ev.state = "failed";
                    ev.detail = "intentional clean failure";
                    emitEvent(ev);
                    return 2;
                }
                if (mode == "crash-loop") {
                    return 13;
                }
                if (mode == "crash-once" && !markerPath.empty()) {
                    if (!std::filesystem::exists(markerPath)) {
                        std::ofstream marker(markerPath);
                        marker << "crashed-once\n";
                        marker.close();
                        return 11;
                    }
                }

                SenderEvent liveEv;
                liveEv.kind = SenderEventKind::State;
                liveEv.state = "live";
                liveEv.detail = "LIVE";
                liveEv.liveInfo.codecName = "AV1";
                liveEv.liveInfo.encoderName = "fake_hw_av1";
                liveEv.liveInfo.hardwareEncoder = true;
                liveEv.liveInfo.shareLink = "https://vdo.ninja/?view=" + cmd->start.startOptions.streamId;
                emitEvent(liveEv);

                SenderEvent statsEv;
                statsEv.kind = SenderEventKind::Stats;
                statsEv.stats.metrics.frameRate = 60.0;
                statsEv.stats.metrics.videoBitrateKbps = cmd->start.encoderConfig.bitrate;
                statsEv.stats.codecName = "AV1";
                statsEv.stats.encoderName = "fake_hw_av1";
                statsEv.stats.hardwareEncoder = true;
                emitEvent(statsEv);
                break;
            }
            case SenderCommandKind::Stop: {
                if (mode == "ignore-stop") {
                    break;
                }
                SenderEvent stopped;
                stopped.kind = SenderEventKind::State;
                stopped.state = "stopped";
                stopped.detail = "Stopped";
                emitEvent(stopped);
                return 0;
            }
            case SenderCommandKind::GetDiagnostics: {
                SenderEvent diag;
                diag.kind = SenderEventKind::Diagnostics;
                diag.diagnosticsJson =
                    "{\"schema\":\"spout-put-diagnostics-v1\",\"fake\":true}";
                emitEvent(diag);
                break;
            }
            case SenderCommandKind::SetLiveBitrate:
                if (mode == "crash-on-bitrate") {
                    return 11;
                }
                break;
            case SenderCommandKind::SetMutes:
            case SenderCommandKind::SetSendPacing:
            case SenderCommandKind::SetShoulderClamp:
            case SenderCommandKind::RefreshPeerTransports:
                break;
        }
    }
    return 0;
}
