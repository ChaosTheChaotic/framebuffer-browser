#include "filechooser.hh"

#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontInfo>
#include <QFontDatabase>
#include <QKeySequence>
#include <QPointer>
#include <QShortcut>
#include <QStackedWidget>
#include <QTemporaryDir>
// qtermwidget installs its headers under include/qtermwidget6/
// CMakes target normally adds that directory, fall back to the prefixed path if it didnt
#if __has_include(<qtermwidget.h>)
#include <qtermwidget.h>
#else
#include <qtermwidget6/qtermwidget.h>
#endif
#include <utility>

namespace {

QString helperPath(const char *name) {
  return TermFileChooser::helperDir() + QLatin1Char('/') + QLatin1String(name);
}

// A terminal draws on a grid of cells measured from the font, so every glyph
// has to advance by the same whole number of pixels. A proportional font, or
// fractional advances (QT_SCALE_FACTOR makes those common; full hinting rounds
// them), put the text off the grid: characters shift when the cursor moves and
// box drawing does not meet.
QFont terminalFont(const TermFileChooser::Options &o) {
  QFont f = o.fontFamily.isEmpty()
                ? QFontDatabase::systemFont(QFontDatabase::FixedFont)
                : QFont(o.fontFamily);
  f.setStyleHint(QFont::Monospace);
  f.setFixedPitch(true);

  if (!QFontInfo(f).fixedPitch()) {
    // The requested or default family is not monospaced (the system fixed font
    // is only a guess when no theme is loaded). Look for one that is.
    static const char *const preferred[] = {
        "DejaVu Sans Mono", "Liberation Mono", "Noto Sans Mono",
        "JetBrains Mono",   "Hack",            "Cousine"};
    QString found;
    const QStringList families = QFontDatabase::families();
    for (const char *name : preferred)
      if (families.contains(QLatin1String(name))) {
        found = QLatin1String(name);
        break;
      }
    if (found.isEmpty())
      for (const QString &fam : families)
        if (QFontDatabase::isFixedPitch(fam)) {
          found = fam;
          break;
        }
    if (found.isEmpty())
      qWarning() << "File chooser: no monospaced font installed,"
                 << "the terminal will look wrong";
    else {
      if (!o.fontFamily.isEmpty())
        qWarning() << "File chooser: chooserFont" << o.fontFamily
                   << "is not monospaced, using" << found;
      f.setFamily(found);
    }
  }

  f.setKerning(false);
  f.setHintingPreference(QFont::PreferFullHinting);
  f.setStyleStrategy(QFont::PreferAntialias);
  if (o.fontSize > 0)
    f.setPointSize(o.fontSize);
  return f;
}

bool localeIsUtf8() {
  for (const char *var : {"LC_ALL", "LC_CTYPE", "LANG"}) {
    const QString v = qEnvironmentVariable(var);
    if (v.isEmpty())
      continue; // the first one that is set decides
    return v.contains(QLatin1String("utf-8"), Qt::CaseInsensitive) ||
           v.contains(QLatin1String("utf8"), Qt::CaseInsensitive);
  }
  return false;
}

} // namespace

TermFileChooser::TermFileChooser(QStackedWidget *host, Options opts)
    : host_(host), opts_(std::move(opts)) {}

QString TermFileChooser::helperDir() {
  const QString env = qEnvironmentVariable("FBBROWSER_CHOOSER_DIR");
  if (!env.isEmpty())
    return env;
  return QCoreApplication::applicationDirPath() + QStringLiteral("/chooser");
}

QString TermFileChooser::helperProblem() {
  const char *const names[] = {"session", "yield"};
  for (const char *name : names) {
    const QString path = helperPath(name);
    const QFileInfo fi(path); // follows symlinks, so a linked script is judged by its target
    if (!fi.exists())
      return path + QStringLiteral(" does not exist");
    if (!fi.isFile())
      return path + QStringLiteral(" is not a file");
    if (!fi.isExecutable())
      return path + QStringLiteral(" is not executable (chmod +x it)");
  }
  return {};
}

QStringList TermFileChooser::choose(const Request &req) {
  if (busy_)
    return {}; // one at a time, the terminal already owns the window

  // The result travels through a file, yield writes it, we read it once the
  // shell has ended
  QTemporaryDir tmp;
  if (!tmp.isValid()) {
    qWarning() << "File chooser: cannot create a temporary directory";
    return {};
  }
  const QString outPath = tmp.filePath(QStringLiteral("selection"));

  QString startDir = lastDir_;
  if (startDir.isEmpty() || !QFileInfo(startDir).isDir())
    startDir = QDir::homePath();

  // Added on top of the browser's own environment
	// session strips the parts of that which only make sense for the browser (preload shims, Qt platform).
  QStringList env;
  env << QStringLiteral("TERM=xterm-256color")
      << QStringLiteral("COLORTERM=truecolor")
      << QStringLiteral("YIELD_SAVE_PATH=") + outPath
      << QStringLiteral("YIELD_MODE_MULTIPLE=") +
             QString::number(req.multiple ? 1 : 0)
      << QStringLiteral("YIELD_MODE_DIR=") +
             QString::number(req.directory ? 1 : 0)
      << QStringLiteral("YIELD_MODE_SAVE=") + QString::number(req.save ? 1 : 0)
      << QStringLiteral("YIELD_SUGGESTED=") + req.suggested
      << QStringLiteral("YIELD_ACCEPT=") + req.accept.join(QStringLiteral(", "));
  if (!opts_.shell.isEmpty())
    env << QStringLiteral("FBB_CHOOSER_SHELL=") + opts_.shell;

  // yield is only on PATH inside this shell, the package does not install it
  // into the system profile
  const QString path = qEnvironmentVariable("PATH");
  env << QStringLiteral("PATH=") + helperDir() +
             (path.isEmpty() ? QString() : QLatin1Char(':') + path);

  // Line drawing characters arrive as UTF-8. Under a C/POSIX locale (typical
  // on a bare VT login) TUIs fall back to ASCII or show raw escape junk.
  if (!localeIsUtf8())
    env << QStringLiteral("LC_CTYPE=C.UTF-8");

  auto *term = new QTermWidget(0, host_); // start the shell later
  term->setTerminalFont(terminalFont(opts_));
  term->setColorScheme(QStringLiteral("Linux"));
  term->setScrollBarPosition(QTermWidget::NoScrollBar);
  term->setShellProgram(helperPath("session"));
  term->setWorkingDirectory(startDir);
  term->setEnvironment(env);

  // Same copy/paste keys as the console terminal
  const auto bind = [term](const char *seq, void (QTermWidget::*slot)()) {
    auto *sc = new QShortcut(QKeySequence(QString::fromLatin1(seq)), term);
    sc->setContext(Qt::WidgetWithChildrenShortcut);
    QObject::connect(sc, &QShortcut::activated, term, slot);
  };
  bind("Ctrl+Shift+C", &QTermWidget::copyClipboard);
  bind("Ctrl+Shift+V", &QTermWidget::pasteClipboard);

  QPointer<QWidget> prevPage = host_->currentWidget();
  QPointer<QWidget> prevFocus = QApplication::focusWidget();
  host_->addWidget(term);
  host_->setCurrentWidget(term);
  term->setFocus();

  busy_ = true;
  bool done = false;
  QEventLoop loop;
  QObject::connect(term, &QTermWidget::finished, &loop, [&] {
    done = true;
    loop.quit();
  });
  term->startShellProgram();
  if (!done) // the shell may already have failed to start
    loop.exec();

  // done is false if the loop was left because the application is quitting
  QStringList picked;
  if (done) {
    QFile f(outPath);
    if (f.open(QIODevice::ReadOnly)) {
      for (const QByteArray &p : f.readAll().split('\0'))
        if (!p.isEmpty())
          picked << QFile::decodeName(p);
    }
  }

  host_->removeWidget(term);
  if (prevPage)
    host_->setCurrentWidget(prevPage);
  delete term; // closing the pty also hangs up anything still running in it
  if (prevFocus)
    prevFocus->setFocus();
  busy_ = false;

  if (!req.multiple && picked.size() > 1)
    picked = picked.mid(0, 1);

  if (!picked.isEmpty()) {
    const QFileInfo fi(picked.first());
    lastDir_ = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
    // Qts own dialog hands Chromium folders with a trailing slash too
    if (req.directory)
      for (QString &p : picked)
        if (!p.endsWith(QLatin1Char('/')))
          p += QLatin1Char('/');
  }
  return picked;
}
