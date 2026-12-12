#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QWidget>

class QSocketNotifier;

// Makes the browser a good citizen of the VT it runs on.
//
// Switching away is started by libfbbrowser-vtswitch.so (Ctrl+Alt+F<n>). The
// VT is put in VT_PROCESS mode, so the kernel does not switch until we agree:
//
//  * leaving: stop drawing (the windows are hidden), give up DRM master so the
//    other VT can show itself, release the evdev grabs so it has a keyboard,
//    and only then let the switch go ahead. Every input event Qt still gets is
//    discarded, since the evdev nodes keep feeding the process even when
//    nobody grabs them.
//  * coming back: take DRM master and the grabs again, show the windows, which
//    makes Qt set the mode and draw a fresh frame.
//
// If VT_PROCESS cannot be used the same steps run after the fact, driven by
// /sys/class/tty/tty0/active.
class VtGuard : public QObject {
public:
  explicit VtGuard(QObject *parent = nullptr);
  ~VtGuard() override;

  bool enabled() const { return ownVt_ > 0 && activeFd_ >= 0; }
  bool away() const { return away_; }

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;

private:
  void check();
  int activeVt() const;
  bool installProcessMode();
  void onSignal();
  void leave();
  void enter();
  void releaseGrabs();
  void restoreGrabs();
  int dropMaster();
  bool takeMaster(bool quiet);
  void settleInput();

  int ownVt_ = 0;     // VT we were started on, 0 = not a kernel VT
  int ttyFd_ = -1;    // our controlling terminal
  int activeFd_ = -1; // /sys/class/tty/tty0/active
  bool away_ = false;
  bool processMode_ = false;
  bool returning_ = false;      // back on screen, keyboard not handed back yet
  QElapsedTimer settleClock_;
  bool quitOnLastClosed_ = true;
  QSet<int> released_;               // evdev fds whose grab we gave up
  QSet<int> masters_;                // DRM fds whose master we gave up
  QList<QPointer<QWidget>> hidden_;  // windows hidden while away
  QTimer poll_;                      // fallback and hotplug sweep
  QSocketNotifier *notifier_ = nullptr;
  QSocketNotifier *sigNotifier_ = nullptr;
};
