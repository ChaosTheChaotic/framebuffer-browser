#include "vtguard.hh"

#include <QApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QSocketNotifier>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {

// Stable kernel ABI (drm.h): set / drop the DRM master of an open card node
constexpr unsigned long kDrmSetMaster = _IO('d', 0x1e);
constexpr unsigned long kDrmDropMaster = _IO('d', 0x1f);

// VT_PROCESS notifications arrive as signals. The handler only writes a byte
// to a pipe, the real work happens on the main thread
int g_sigPipe[2] = {-1, -1};
int g_relSig = 0;

void vtSignal(int sig) {
  const int saved = errno;
  const unsigned char b = sig == g_relSig ? 'r' : 'a';
  if (::write(g_sigPipe[1], &b, 1) < 0) {
    // pipe full: a request is already pending
  }
  errno = saved;
}

// Number of the kernel VT behind this tty descriptor, 0 if it is not one
int vtNumber(int fd) {
  unsigned int dev = 0;
  if (::ioctl(fd, TIOCGDEV, &dev) == 0 && major(dev) == 4 && minor(dev) >= 1 &&
      minor(dev) <= 63)
    return static_cast<int>(minor(dev));
  return 0;
}

// Our own descriptors whose target starts with prefix. The grab and the DRM
// master belong to the open file, so they have to be changed through one of
// these very descriptors, whoever opened them (Qt, libinput, Mesa)
QList<int> fdsPointingTo(const char *prefix) {
  QList<int> fds;
  const size_t plen = std::strlen(prefix);
  DIR *d = ::opendir("/proc/self/fd");
  if (!d)
    return fds;
  const int self = ::dirfd(d);
  while (const dirent *e = ::readdir(d)) {
    char *end = nullptr;
    const long fd = std::strtol(e->d_name, &end, 10);
    if (end == e->d_name || *end || fd == self)
      continue;
    char link[64];
    char target[128];
    std::snprintf(link, sizeof link, "/proc/self/fd/%ld", fd);
    const ssize_t n = ::readlink(link, target, sizeof target - 1);
    if (n <= 0)
      continue;
    target[n] = '\0';
    if (std::strncmp(target, prefix, plen) == 0)
      fds.append(static_cast<int>(fd));
  }
  ::closedir(d);
  return fds;
}

// True while a keyboard key (not a mouse button) is held on this device
bool anyKeyDown(int fd) {
  unsigned char keys[(KEY_MAX + 8) / 8];
  std::memset(keys, 0, sizeof keys);
  if (::ioctl(fd, EVIOCGKEY(sizeof keys), keys) < 0)
    return false;
  for (int i = 0; i < BTN_MISC / 8; ++i)
    if (keys[i])
      return true;
  return false;
}

} // namespace

VtGuard::VtGuard(QObject *parent) : QObject(parent) {
  const QString platform = QGuiApplication::platformName();
  if (!platform.startsWith(QLatin1String("eglfs")) &&
      !platform.startsWith(QLatin1String("linuxfb")))
    return; // wayland etc.: the compositor owns VT switching

  ttyFd_ = ::open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
  ownVt_ = ttyFd_ >= 0 ? vtNumber(ttyFd_) : 0;
  if (ownVt_ == 0) {
    qInfo("VT guard: not started from a kernel VT, VT switching is off");
    if (ttyFd_ >= 0)
      ::close(ttyFd_);
    ttyFd_ = -1;
    return;
  }
  activeFd_ = ::open("/sys/class/tty/tty0/active",
                     O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (activeFd_ < 0) {
    qWarning("VT guard: cannot open /sys/class/tty/tty0/active, disabled");
    return;
  }

  qApp->installEventFilter(this);

  // sysfs signals a VT change as an exceptional condition on this file
  notifier_ = new QSocketNotifier(activeFd_, QSocketNotifier::Exception, this);
  connect(notifier_, &QSocketNotifier::activated, this, &VtGuard::check);
  // Safety net, and it also catches input devices opened while we are away
  poll_.setInterval(250);
  connect(&poll_, &QTimer::timeout, this, &VtGuard::check);
  poll_.start();

  processMode_ = installProcessMode();
  qInfo("VT guard: on VT %d, %s", ownVt_,
        processMode_ ? "kernel handshake (VT_PROCESS)"
                     : "watching sysfs only (VT_PROCESS unavailable)");
  check();
}

VtGuard::~VtGuard() {
  if (processMode_ && ttyFd_ >= 0) {
    struct vt_mode vm;
    std::memset(&vm, 0, sizeof vm);
    vm.mode = VT_AUTO;
    ::ioctl(ttyFd_, VT_SETMODE, &vm);
  }
  if (ttyFd_ >= 0)
    ::close(ttyFd_);
  if (activeFd_ >= 0)
    ::close(activeFd_);
}

// Asks the kernel to wait for us on every switch from or to this VT
bool VtGuard::installProcessMode() {
  if (::pipe2(g_sigPipe, O_CLOEXEC | O_NONBLOCK) != 0)
    return false;
  g_relSig = SIGRTMIN + 4;
  const int acqSig = SIGRTMIN + 5;

  struct sigaction sa;
  std::memset(&sa, 0, sizeof sa);
  sa.sa_handler = vtSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  if (::sigaction(g_relSig, &sa, nullptr) != 0 ||
      ::sigaction(acqSig, &sa, nullptr) != 0)
    return false;

  // Last writer wins, so this also replaces whatever Qt's own VT handler set
  struct vt_mode vm;
  std::memset(&vm, 0, sizeof vm);
  vm.mode = VT_PROCESS;
  vm.relsig = static_cast<short>(g_relSig);
  vm.acqsig = static_cast<short>(acqSig);
  if (::ioctl(ttyFd_, VT_SETMODE, &vm) != 0) {
    qWarning("VT guard: VT_SETMODE failed: %s", std::strerror(errno));
    return false;
  }

  sigNotifier_ = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, this);
  connect(sigNotifier_, &QSocketNotifier::activated, this, &VtGuard::onSignal);
  return true;
}

// The kernel wants to switch away from us ('r') or has switched back ('a')
void VtGuard::onSignal() {
  unsigned char b[16];
  const ssize_t n = ::read(g_sigPipe[0], b, sizeof b);
  for (ssize_t i = 0; i < n; ++i) {
    if (b[i] == 'r') {
      if (!away_ || returning_)
        leave();
      ::ioctl(ttyFd_, VT_RELDISP, 1); // go ahead, the display is yours
    } else if (b[i] == 'a') {
      ::ioctl(ttyFd_, VT_RELDISP, VT_ACKACQ);
      if (away_ && !returning_)
        enter();
    }
  }
}

// "tty3\n" -> 3, -1 if it cannot be read
int VtGuard::activeVt() const {
  char buf[32];
  // Reading from the start is also what re-arms the sysfs notification
  if (::lseek(activeFd_, 0, SEEK_SET) < 0)
    return -1;
  const ssize_t n = ::read(activeFd_, buf, sizeof buf - 1);
  if (n <= 3)
    return -1;
  buf[n] = '\0';
  if (std::strncmp(buf, "tty", 3) != 0)
    return -1;
  return std::atoi(buf + 3);
}

void VtGuard::check() {
  if (away_)
    releaseGrabs(); // picks up devices that appeared while we were away
  else if (!masters_.isEmpty() && takeMaster(true)) {
    // The master was not free when we came back. Qt's page flips failed
    // until now, so ask for a new frame
    qInfo("VT guard: DRM master regained late, repainting");
    for (QWidget *w : QApplication::topLevelWidgets())
      w->update();
  }
  if (processMode_)
    return; // the kernel tells us through signals
  const int active = activeVt();
  if (active > 0) {
    const bool elsewhere = active != ownVt_;
    if (elsewhere && (!away_ || returning_))
      leave();
    else if (!elsewhere && away_ && !returning_)
      enter();
  }
}

void VtGuard::leave() {
  away_ = true; // from here on events are dropped
  returning_ = false;

  // Stop drawing. A hidden window has no surface to flip and its page idles.
  // Hiding the last window must not end the application
  quitOnLastClosed_ = QGuiApplication::quitOnLastWindowClosed();
  QGuiApplication::setQuitOnLastWindowClosed(false);
  // Keep what an earlier leave() already hid: clearing the list here made a
  // second leave() forget every window, and nothing was shown on return.
  // hide() runs the event loop, so a widget can be deleted under us: QPointer
  QList<QPointer<QWidget>> now;
  for (QWidget *w : QApplication::topLevelWidgets())
    now.append(w);
  for (const QPointer<QWidget> &w : std::as_const(now))
    if (w && w->isVisible()) {
      if (!hidden_.contains(w))
        hidden_.append(w);
      w->hide();
    }

  const int masters = dropMaster();
  const int before = released_.size();
  releaseGrabs();
  qInfo("VT guard: VT %d left the screen (%d DRM master(s), %d evdev grab(s) "
        "given up, %lld window(s) hidden)",
        ownVt_, masters, int(released_.size() - before),
        (long long)hidden_.size());
}

void VtGuard::enter() {
  takeMaster(false); // before anything draws, check() retries if it fails
  QGuiApplication::setQuitOnLastWindowClosed(quitOnLastClosed_);
  for (const QPointer<QWidget> &w : std::as_const(hidden_))
    if (w) {
      w->show(); // a fresh surface, so Qt sets the mode again
      w->activateWindow();
    }
  hidden_.clear();
  qInfo("VT guard: back on VT %d", ownVt_);

  // Input stays dropped until the keys that brought us here are released
  returning_ = true;
  settleClock_.start();
  settleInput();
}

// A grab hides every event from the kernel's own keyboard handler. A key that
// is still down when it starts (the Ctrl+Alt of the VT switch) would have its
// release swallowed, and the console would keep it "pressed" for good: Alt+arrow
// then switches VTs after the browser has quit. So wait until all keys are up
void VtGuard::settleInput() {
  if (!returning_)
    return; // we were sent away again meanwhile
  bool held = false;
  for (const int fd : std::as_const(released_))
    if (anyKeyDown(fd)) {
      held = true;
      break;
    }
  if (held && settleClock_.elapsed() < 5000) {
    QTimer::singleShot(20, this, &VtGuard::settleInput);
    return;
  }
  if (held)
    qWarning("VT guard: a key is still held after 5 s, taking the keyboard anyway");
  restoreGrabs();
  returning_ = false;
  away_ = false;
}

// EVIOCGRAB takes a pointer-sized argument: non-null = grab, null = release
void VtGuard::releaseGrabs() {
  for (const int fd : fdsPointingTo("/dev/input/event"))
    // Succeeds only for an fd that actually holds the grab (evdev grab=1).
    // Under libinput nothing is grabbed, the call fails and nothing changes.
    if (::ioctl(fd, EVIOCGRAB, nullptr) == 0)
      released_.insert(fd);
}

void VtGuard::restoreGrabs() {
  const QList<int> live = fdsPointingTo("/dev/input/event");
  for (const int fd : std::as_const(released_))
    if (live.contains(fd))
      ::ioctl(fd, EVIOCGRAB, reinterpret_cast<void *>(1));
  released_.clear();
}

// Only the master of a card can drop it, and only a card that was dropped can
// be taken back, so this touches exactly what Qt holds
int VtGuard::dropMaster() {
  int n = 0;
  for (const int fd : fdsPointingTo("/dev/dri/card"))
    if (::ioctl(fd, kDrmDropMaster, 0) == 0) {
      masters_.insert(fd);
      ++n;
    }
  return n;
}

// True when nothing is left to take back. A failed fd stays in masters_ so
// check() can try again; only the first attempt is logged
bool VtGuard::takeMaster(bool quiet) {
  const QList<int> live = fdsPointingTo("/dev/dri/card");
  QSet<int> failed;
  for (const int fd : std::as_const(masters_)) {
    if (!live.contains(fd))
      continue; // closed meanwhile
    if (::ioctl(fd, kDrmSetMaster, 0) != 0) {
      if (!quiet)
        qWarning("VT guard: cannot take DRM master back on fd %d: %s", fd,
                 std::strerror(errno));
      failed.insert(fd);
    }
  }
  masters_ = failed;
  return failed.isEmpty();
}

bool VtGuard::eventFilter(QObject *, QEvent *event) {
  if (!away_)
    return false;
  switch (event->type()) {
  case QEvent::KeyPress:
  case QEvent::KeyRelease:
  case QEvent::ShortcutOverride:
  case QEvent::Shortcut:
  case QEvent::InputMethod:
  case QEvent::MouseButtonPress:
  case QEvent::MouseButtonRelease:
  case QEvent::MouseButtonDblClick:
  case QEvent::MouseMove:
  case QEvent::Wheel:
  case QEvent::ContextMenu:
  case QEvent::TouchBegin:
  case QEvent::TouchUpdate:
  case QEvent::TouchEnd:
  case QEvent::TouchCancel:
  case QEvent::TabletPress:
  case QEvent::TabletMove:
  case QEvent::TabletRelease:
  case QEvent::NativeGesture:
    return true;
  default:
    return false;
  }
}
