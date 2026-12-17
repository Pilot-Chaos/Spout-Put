#include <QtTest/QtTest>

#include <objbase.h>
#include <windows.h>

#include <thread>

#include "versus/video/com_apartment.h"

namespace {

struct WorkerProbe {
    HRESULT apartmentBefore = E_FAIL;
    APTTYPE apartmentTypeBefore = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifierBefore = APTTYPEQUALIFIER_NONE;
    bool usable = false;
    HRESULT apartmentAfter = E_FAIL;
    APTTYPE apartmentTypeAfter = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifierAfter = APTTYPEQUALIFIER_NONE;
};

// Runs on a freshly spawned std::thread and records the apartment state before and after
// ScopedComApartment initializes COM for this thread.
void probeWorkerApartment(WorkerProbe *probe) {
    probe->apartmentBefore =
        CoGetApartmentType(&probe->apartmentTypeBefore, &probe->qualifierBefore);

    versus::video::ScopedComApartment apartment;
    probe->usable = apartment.usable();

    probe->apartmentAfter =
        CoGetApartmentType(&probe->apartmentTypeAfter, &probe->qualifierAfter);
}

}  // namespace

class TestComApartment : public QObject {
    Q_OBJECT

  private slots:
    void testSpawnedThreadGetsItsOwnApartment();
};

// Mutation-red: a process-static CoInitializeEx guard would initialize COM only on the thread
// that constructs the first guard. Every later thread would keep the implicit MTA that Windows
// assigns when the process already owns an MTA, so its qualifier stays
// APTTYPEQUALIFIER_IMPLICIT_MTA for its whole life and the post-construction assertions fail.
void TestComApartment::testSpawnedThreadGetsItsOwnApartment() {
    const HRESULT mainInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool mainInitialized = SUCCEEDED(mainInit);
    QVERIFY2(
        mainInitialized || mainInit == RPC_E_CHANGED_MODE,
        "Main thread must take an STA or already own an apartment");

    WorkerProbe probes[2];
    std::thread first(probeWorkerApartment, &probes[0]);
    std::thread second(probeWorkerApartment, &probes[1]);
    first.join();
    second.join();

    if (mainInitialized) {
        CoUninitialize();
    }

    for (const WorkerProbe &probe : probes) {
        // A fresh thread has no COM apartment of its own. When the process already owns an
        // MTA, Windows instead places the thread in the documented implicit MTA, so both
        // states are valid preconditions; explicit per-thread initialization is what the
        // guard must add.
        const bool hadNoApartment = probe.apartmentBefore == CO_E_NOTINITIALIZED;
        const bool inImplicitMta = probe.apartmentBefore == S_OK &&
                                   probe.apartmentTypeBefore == APTTYPE_MTA &&
                                   probe.qualifierBefore == APTTYPEQUALIFIER_IMPLICIT_MTA;
        QVERIFY2(
            hadNoApartment || inImplicitMta,
            "Fresh thread must have no apartment or sit in the implicit MTA");

        QVERIFY2(probe.usable, "ScopedComApartment must be usable on its own thread");

        QCOMPARE(probe.apartmentAfter, static_cast<HRESULT>(S_OK));
        QCOMPARE(static_cast<int>(probe.apartmentTypeAfter), static_cast<int>(APTTYPE_MTA));
        QVERIFY2(
            probe.qualifierAfter != APTTYPEQUALIFIER_IMPLICIT_MTA,
            "Explicit CoInitializeEx must replace the implicit MTA for this thread");
        QCOMPARE(
            static_cast<int>(probe.qualifierAfter),
            static_cast<int>(APTTYPEQUALIFIER_NONE));
    }
}

QTEST_GUILESS_MAIN(TestComApartment)
#include "test_com_apartment.moc"
