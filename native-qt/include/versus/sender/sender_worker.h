#pragma once

#include "versus/sender/sender_worker_protocol.h"

namespace versus::sender {

// True when the worker's preflight must find a usable external FFmpeg before it starts: a muxed
// output, an alpha workflow, or an encoder route that leaves the in-process Media Foundation path.
// The route is derived from the same primary encoder config the app hands the encoder, so an
// AV1/HEVC session that will run in-process is not made to depend on FFmpeg.
[[nodiscard]] bool senderStartRequiresFfmpeg(const SenderStartConfig &config);

// Entry point for `spout-put.exe --sender-worker`.
// Runs a single isolated VersusApp instance driven by JSON lines on stdin/stdout.
int runSenderWorker(int argc, char **argv);

}  // namespace versus::sender
