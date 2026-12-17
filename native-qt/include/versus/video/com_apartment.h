#pragma once

#ifdef _WIN32

#include <objbase.h>
#include <windows.h>

namespace versus::video {

// Media Foundation is process-scoped (never MFShutdown while the process is alive), whereas Windows
// COM apartments are strictly per-thread: each thread initializes COM once via thread_local RAII
// and calls CoUninitialize on thread exit when SUCCEEDED(hr).
class ScopedComApartment {
  public:
    ScopedComApartment() {
        struct ThreadComGuard {
            HRESULT hr = E_FAIL;
            bool initialized = false;
            bool usable = false;
            ThreadComGuard() {
                hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                initialized = SUCCEEDED(hr);
                usable = initialized || hr == RPC_E_CHANGED_MODE;
            }
            ~ThreadComGuard() {
                if (initialized) {
                    CoUninitialize();
                }
            }
        };
        thread_local ThreadComGuard guard;
        initialized_ = guard.initialized;
        usable_ = guard.usable;
        result_ = guard.hr;
    }

    ~ScopedComApartment() = default;

    bool usable() const { return usable_; }
    HRESULT result() const { return result_; }

  private:
    bool initialized_ = false;
    bool usable_ = false;
    HRESULT result_ = E_FAIL;
};

}  // namespace versus::video

#endif  // _WIN32
