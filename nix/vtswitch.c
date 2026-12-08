// vtswitch.c: Ctrl+Alt+F1..F12 switch virtual terminals while the browser has
// the keyboard.
//
// Preloaded into the browser (LD_PRELOAD). It looks at the raw evdev events
// that pass through read(), exactly as the kernel produced them, so it does
// not matter whether Qt reads the keyboard itself or through libinput, or what
// the keymap says (Qt's evdev handler swallows these chords, and with libinput
// they turn into XF86Switch_VT_n keysyms that nothing acts on). It never
// changes or drops an event, it only asks the kernel to switch.
//
// VT_ACTIVATE is allowed because the browser was started from the VT's own
// login: that VT is its controlling terminal, and the owner of the controlling
// terminal may switch away from it without any privilege.
#define _GNU_SOURCE
#undef _FORTIFY_SOURCE // we define __read_chk ourselves
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/vt.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#define INPUT_MAJOR_NR 13

enum { M_LCTRL = 1, M_RCTRL = 2, M_LALT = 4, M_RALT = 8 };

static atomic_uint mods;        // which of the modifiers above are down
static atomic_int tty_fd = -1;  // /dev/tty, opened on first use
static atomic_flag warned = ATOMIC_FLAG_INIT;

static void warn_once(const char *what) {
  if (!atomic_flag_test_and_set(&warned))
    fprintf(stderr, "fbbrowser: VT switching: %s failed: %s\n", what,
            strerror(errno));
}

// A descriptor is a kernel VT console if VT_GETSTATE works on it. A pty, a
// serial line or a kmscon terminal answers ENOTTY
static int is_vt(int fd) {
  struct vt_stat st;
  return ioctl(fd, VT_GETSTATE, &st) == 0;
}

// Find a VT to send VT_ACTIVATE to, once. Standard streams first (that is what
// Qt itself uses), then the controlling terminal, then /dev/tty0
static int find_vt_fd(void) {
  for (int fd = 0; fd <= 2; fd++)
    if (is_vt(fd))
      return fcntl(fd, F_DUPFD_CLOEXEC, 10); // private copy, nobody can close it
  static const char *const paths[] = {"/dev/tty", "/dev/tty0"};
  for (unsigned i = 0; i < sizeof paths / sizeof *paths; i++) {
    const int fd = open(paths[i], O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0)
      continue;
    if (is_vt(fd))
      return fd;
    close(fd);
  }
  return -1;
}

static void switch_vt(int vt) {
  int fd = atomic_load(&tty_fd);
  if (fd < 0) {
    fd = find_vt_fd();
    if (fd < 0) {
      if (!atomic_flag_test_and_set(&warned))
        fprintf(stderr,
                "fbbrowser: VT switching: none of stdin/stdout/stderr, /dev/tty "
                "or /dev/tty0 is a kernel VT. Start the browser directly from a "
                "getty login on a VT (not tmux, screen, ssh, sudo or kmscon)\n");
      return;
    }
    int none = -1;
    if (!atomic_compare_exchange_strong(&tty_fd, &none, fd)) {
      close(fd); // another thread was first
      fd = none;
    }
  }
  if (ioctl(fd, VT_ACTIVATE, vt) < 0)
    warn_once("VT_ACTIVATE (EPERM: this VT is not the browser's controlling "
              "terminal)");
}

static unsigned mod_bit(unsigned code) {
  switch (code) {
  case KEY_LEFTCTRL:  return M_LCTRL;
  case KEY_RIGHTCTRL: return M_RCTRL;
  case KEY_LEFTALT:   return M_LALT;
  case KEY_RIGHTALT:  return M_RALT;
  default:            return 0;
  }
}

static int fkey_vt(unsigned code) {
  if (code >= KEY_F1 && code <= KEY_F10) return (int)(code - KEY_F1) + 1;
  if (code == KEY_F11) return 11;
  if (code == KEY_F12) return 12;
  return 0;
}

static void inspect(int fd, const void *buf, ssize_t n) {
  const size_t sz = sizeof(struct input_event);
  if (n < (ssize_t)sz || (size_t)n % sz)
    return;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) ||
      major(st.st_rdev) != INPUT_MAJOR_NR)
    return;

  const struct input_event *ev = buf;
  for (size_t i = 0; i < (size_t)n / sz; i++) {
    if (ev[i].type != EV_KEY || ev[i].value == 2) // 2 = autorepeat
      continue;
    const unsigned bit = mod_bit(ev[i].code);
    if (bit) {
      if (ev[i].value)
        atomic_fetch_or(&mods, bit);
      else
        atomic_fetch_and(&mods, ~bit);
      continue;
    }
    if (ev[i].value != 1)
      continue;
    const unsigned m = atomic_load(&mods);
    if ((m & (M_LCTRL | M_RCTRL)) && (m & (M_LALT | M_RALT))) {
      const int vt = fkey_vt(ev[i].code);
      if (vt)
        switch_vt(vt);
    }
  }
}

typedef ssize_t (*read_fn)(int, void *, size_t);
typedef ssize_t (*read_chk_fn)(int, void *, size_t, size_t);

ssize_t read(int fd, void *buf, size_t n) {
  static read_fn real;
  if (!real)
    real = (read_fn)dlsym(RTLD_NEXT, "read");
  const ssize_t r = real(fd, buf, n);
  if (r > 0) {
    const int e = errno;
    inspect(fd, buf, r);
    errno = e;
  }
  return r;
}

// Callers built with _FORTIFY_SOURCE can end up here instead of read()
ssize_t __read_chk(int fd, void *buf, size_t n, size_t buflen) {
  static read_chk_fn real;
  if (!real)
    real = (read_chk_fn)dlsym(RTLD_NEXT, "__read_chk");
  const ssize_t r = real(fd, buf, n, buflen);
  if (r > 0) {
    const int e = errno;
    inspect(fd, buf, r);
    errno = e;
  }
  return r;
}
