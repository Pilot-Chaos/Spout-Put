#pragma once

namespace versus::sender {

// Entry point for `spout-put.exe --sender-worker`.
// Runs a single isolated VersusApp instance driven by JSON lines on stdin/stdout.
int runSenderWorker(int argc, char **argv);

}  // namespace versus::sender
