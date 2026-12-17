#pragma once

#include <mutex>
#include <utility>

#include <QCoreApplication>

namespace versus::receiver {

// Guards the headless command reader thread's access to the QCoreApplication it posts commands to.
//
// The reader is detached during teardown because it may still be blocked on stdin, so the gate has to
// be closed from the main thread first: once detach() has run, every later command is a no-op instead
// of a QMetaObject::invokeMethod on a destroyed application (review 04#5). deliver() answers false in
// that case so the reader can return, and it runs the command under the same lock detach() takes, so
// the null check and the post cannot be split by the teardown.
class ReaderGate {
public:
    void attach(QCoreApplication *application)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        app_ = application;
    }

    void detach()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        app_ = nullptr;
    }

    // Runs `deliver(application)` while the application is attached. Answers false, and delivers
    // nothing, once the gate is closed.
    template <typename Deliver>
    bool deliver(Deliver &&deliver)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (app_ == nullptr) {
            return false;
        }
        std::forward<Deliver>(deliver)(app_);
        return true;
    }

private:
    std::mutex mutex_;
    QCoreApplication *app_ = nullptr;
};

}  // namespace versus::receiver
