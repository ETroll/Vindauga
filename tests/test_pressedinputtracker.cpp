#include <QtTest>

#include "Rdp/PressedInputTracker.h"

using namespace vindauga;

class PressedInputTrackerTest : public QObject {
    Q_OBJECT
private slots:
    void emptyTrackerReleasesNothing() {
        PressedInputTracker tracker;
        QVERIFY(tracker.takeAll().isEmpty());
    }

    void releasedKeyIsNotReleasedAgain() {
        PressedInputTracker tracker;
        tracker.keyDown(0x1F);
        tracker.keyUp(0x1F);
        QVERIFY(tracker.takeAll().isEmpty());
    }

    void heldKeysAreReleasedOnTakeAll() {
        PressedInputTracker tracker;
        tracker.keyDown(0x5B); // Super
        tracker.keyDown(0x18); // O
        tracker.keyUp(0x18);
        tracker.keyDown(0x2A); // Shift

        const auto releases = tracker.takeAll();
        QCOMPARE(releases.keys.size(), 2);
        QVERIFY(releases.keys.contains(0x5B));
        QVERIFY(releases.keys.contains(0x2A));
        QVERIFY(releases.buttons.isEmpty());
    }

    void repeatedPressIsReleasedOnce() {
        PressedInputTracker tracker;
        tracker.keyDown(0x1E);
        tracker.keyDown(0x1E); // auto-repeat
        const auto releases = tracker.takeAll();
        QCOMPARE(releases.keys, QList<quint32>{0x1E});
    }

    void takeAllForgetsEverything() {
        PressedInputTracker tracker;
        tracker.keyDown(0x1E);
        tracker.buttonDown(Qt::LeftButton);
        QVERIFY(!tracker.takeAll().isEmpty());
        QVERIFY(tracker.takeAll().isEmpty());
    }

    void heldButtonsAreReleasedOnTakeAll() {
        PressedInputTracker tracker;
        tracker.buttonDown(Qt::LeftButton);
        tracker.buttonDown(Qt::RightButton);
        tracker.buttonUp(Qt::RightButton);

        const auto releases = tracker.takeAll();
        QCOMPARE(releases.buttons, QList<Qt::MouseButton>{Qt::LeftButton});
        QVERIFY(releases.keys.isEmpty());
    }

    void chordPressesAndReleasesEveryKey() {
        using Events = QList<PressedInputTracker::KeyEvent>;
        const PressedInputTracker tracker;
        QCOMPARE(tracker.chord({37, 64, 119}), (Events{{37, true},
                                                       {64, true},
                                                       {119, true},
                                                       {119, false},
                                                       {64, false},
                                                       {37, false}}));
    }

    void chordLeavesHeldKeysHeld() {
        using Events = QList<PressedInputTracker::KeyEvent>;
        PressedInputTracker tracker;
        tracker.keyDown(37);
        QCOMPARE(tracker.chord({37, 64, 119}),
                 (Events{{64, true}, {119, true}, {119, false}, {64, false}}));
        // A held last key has to go down again to count, and then stays down.
        tracker.keyDown(119);
        QCOMPARE(tracker.chord({37, 64, 119}),
                 (Events{{119, false}, {64, true}, {119, true}, {64, false}}));
        QCOMPARE(tracker.takeAll().keys.size(), 2);
    }

    void clearDropsHeldInputWithoutReturningIt() {
        PressedInputTracker tracker;
        tracker.keyDown(0x1E);
        tracker.buttonDown(Qt::LeftButton);
        tracker.clear();
        QVERIFY(tracker.takeAll().isEmpty());
    }
};

QTEST_APPLESS_MAIN(PressedInputTrackerTest)
#include "test_pressedinputtracker.moc"
