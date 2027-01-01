#include <QtTest>

#include "Rdp/KeyboardCaptureState.h"

using namespace vindauga;

class KeyboardCaptureStateTest : public QObject {
    Q_OBJECT
private:
    static KeyboardCaptureState capturing() {
        KeyboardCaptureState state;
        state.setEnabled(true);
        state.setConnected(true);
        state.setItemFocused(true);
        state.setWindowActive(true);
        return state;
    }

private slots:
    void needsEveryCondition() {
        QVERIFY(!KeyboardCaptureState().wantsCapture());
        QVERIFY(capturing().wantsCapture());
        auto state = capturing();
        state.setEnabled(false);
        QVERIFY(!state.wantsCapture());
        state = capturing();
        state.setConnected(false);
        QVERIFY(!state.wantsCapture());
        state = capturing();
        state.setItemFocused(false);
        QVERIFY(!state.wantsCapture());
        state = capturing();
        state.setWindowActive(false);
        QVERIFY(!state.wantsCapture());
    }

    void togglesOffAndOn() {
        auto state = capturing();
        state.toggle();
        QVERIFY(!state.wantsCapture());
        QVERIFY(state.canToggle());
        state.toggle();
        QVERIFY(state.wantsCapture());
    }

    void cannotToggleWhenDisabled() {
        auto state = capturing();
        state.setEnabled(false);
        QVERIFY(!state.canToggle());
        state.toggle();
        state.setEnabled(true);
        QVERIFY(state.wantsCapture());
    }

    void leavingTheWindowEndsAManualRelease() {
        auto state = capturing();
        state.toggle();
        state.setWindowActive(false);
        QVERIFY(!state.wantsCapture());
        state.setWindowActive(true);
        QVERIFY(state.wantsCapture());
    }

    void newSessionStartsCaptured() {
        auto state = capturing();
        state.toggle();
        state.setConnected(false);
        state.setConnected(true);
        QVERIFY(state.wantsCapture());
    }

    void shortcut() {
        const auto ctrlAlt = Qt::ControlModifier | Qt::AltModifier;
        QVERIFY(KeyboardCaptureState::isToggleShortcut(Qt::Key_Return, ctrlAlt));
        QVERIFY(KeyboardCaptureState::isToggleShortcut(Qt::Key_Enter, ctrlAlt | Qt::KeypadModifier));
        QVERIFY(!KeyboardCaptureState::isToggleShortcut(Qt::Key_Return, Qt::AltModifier));
        QVERIFY(!KeyboardCaptureState::isToggleShortcut(Qt::Key_Return, ctrlAlt | Qt::ShiftModifier));
        QVERIFY(!KeyboardCaptureState::isToggleShortcut(Qt::Key_Tab, ctrlAlt));
    }
};

QTEST_GUILESS_MAIN(KeyboardCaptureStateTest)
#include "test_keyboardcapturestate.moc"
