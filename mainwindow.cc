#include "mainwindow.hh"
#include "adblock.hh"
#include "filechooser.hh"
#include "omnibox.hh"

#include <QApplication>
#include <QClipboard>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QNetworkProxy>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <QWebEngineExtensionInfo>
#include <QWebEngineExtensionManager>
#include <QWebEngineFullScreenRequest>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineSettings>
#include <functional>
#include <optional>
#include <utility>

namespace {
template <typename T> struct JConv;

template <> struct JConv<int> {
  static bool ok(const QJsonValue &v) { return v.isDouble(); }
  static int get(const QJsonValue &v) { return v.toInt(); }
  static constexpr const char *what = "an int";
};
template <> struct JConv<bool> {
  static bool ok(const QJsonValue &v) { return v.isBool(); }
  static bool get(const QJsonValue &v) { return v.toBool(); }
  static constexpr const char *what = "a bool";
};
template <> struct JConv<QString> {
  static bool ok(const QJsonValue &v) { return v.isString(); }
  static QString get(const QJsonValue &v) { return v.toString(); }
  static constexpr const char *what = "a string";
};

// Assign if key exists and has right type, otherwise print
template <typename T>
void readOpt(const QJsonObject &o, const char *key, T &out) {
  const auto it = o.constFind(QLatin1String(key));
  if (it == o.constEnd())
    return;
  using C = JConv<T>;
  if (!C::ok(*it)) {
    qWarning() << "Expected" << key << "to be" << C::what << ". Ignoring";
    return;
  }
  out = C::get(*it);
}

template <typename Filter>
void readStringArray(const QJsonObject &o, const char *key, QStringList &out,
                     const Filter &filter, const char *what) {
  const auto it = o.constFind(QLatin1String(key));
  if (it == o.constEnd())
    return;
  if (!it->isArray()) {
    qWarning() << key << "should be an array of" << what << ". Ignoring";
    return;
  }
  QStringList result;
  for (const QJsonValue &v : it->toArray())
    if (v.isString())
      if (auto s = filter(v.toString()))
        result << std::move(*s);
  out = std::move(result);
}

} // namespace

namespace {
// How long first nav may be held whilst filter lists loaded
constexpr int kAdblockStartupGraceMs = 500;
struct ShortcutDef {
  const char *name;
  QKeySequence seq;
  void (MainWindow::*slot)();
};
constexpr int kLateReloadWindowMs =
    8000; // dont yank pages the user has settled into

} // namespace

// void MainWindow::closeEvent(QCloseEvent *) {
//   // writeSettings();
// }

namespace {
// Receives the commands vimkeys.js sends as console.log(TOKEN + cmd). Messages
// that dont carry the token are ordinary page console output
// Also sends the pages file pickers to the terminal chooser when that is
// enabled
class VimPage : public QWebEnginePage {
public:
  // (FileSelectionMode as int, old files, accepted MIME types) -> chosen files
  using ChooseFn =
      std::function<QStringList(int, const QStringList &, const QStringList &)>;

  // Makes the tab for a window the page opens (window.open, target=_blank)
  // and returns its page, or nullptr to refuse
  using CreateFn = std::function<QWebEnginePage *(WebWindowType)>;

  VimPage(QWebEngineProfile *profile, QString token,
          std::function<void(const QString &)> onCmd, ChooseFn onChoose,
          CreateFn onCreate, QObject *parent)
      : QWebEnginePage(profile, parent), token_(std::move(token)),
        onCmd_(std::move(onCmd)), onChoose_(std::move(onChoose)),
        onCreate_(std::move(onCreate)) {}

protected:
  // Without this override Qt refuses every window.open() and target=_blank
  // link. The page that is returned keeps its window.opener link to this one,
  // which "Sign in with Google" popups need to hand their result back.
  QWebEnginePage *createWindow(WebWindowType type) override {
    return onCreate_ ? onCreate_(type) : nullptr;
  }

  QStringList chooseFiles(FileSelectionMode mode, const QStringList &oldFiles,
                          const QStringList &accept) override {
    if (onChoose_)
      return onChoose_(static_cast<int>(mode), oldFiles, accept);
    return QWebEnginePage::chooseFiles(mode, oldFiles, accept); // Qts dialog
  }

  void javaScriptConsoleMessage(JavaScriptConsoleMessageLevel level,
                                const QString &msg, int line,
                                const QString &src) override {
    if (msg.startsWith(token_)) {
      onCmd_(msg.mid(token_.size()));
      return;
    }
    QWebEnginePage::javaScriptConsoleMessage(level, msg, line, src);
  }

private:
  QString token_;
  std::function<void(const QString &)> onCmd_;
  ChooseFn onChoose_;
  CreateFn onCreate_;
};

QString cleanedUserAgent(const QString &defaultUa) {
  static const QRegularExpression tok(QStringLiteral(R"(\s*QtWebEngine/\S+)"));
  QString ua = defaultUa;
  ua.remove(tok);
  return ua.trimmed();
}
} // namespace

void MainWindow::installVimKeys() {
  if (!optVimKeys)
    return;
  QFile f(QStringLiteral(":/vimkeys/vimkeys.js"));
  if (!f.open(QIODevice::ReadOnly)) {
    qWarning() << "vimkeys: missing resource :/vimkeys/vimkeys.js";
    return;
  }
  QString src = QString::fromUtf8(f.readAll());
  src.replace(QStringLiteral("__FBB_TOKEN__"), vimToken);
  src.replace(QStringLiteral("__FBB_DISABLED_HOSTS__"),
              QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(
                                                  optVimDisabledHosts))
                                    .toJson(QJsonDocument::Compact)));

  QWebEngineScript s;
  s.setName(
      QStringLiteral("fbb-vimkeys")); // adblock only removes "fbb-adblock:*"
  s.setInjectionPoint(QWebEngineScript::DocumentCreation);
  s.setWorldId(QWebEngineScript::ApplicationWorld); // isolated from the page
  s.setRunsOnSubFrames(false);
  s.setSourceCode(src);
  profile->scripts()->insert(s);
}

void MainWindow::vimCommand(QWebEngineView *src, const QString &cmd) {
  if (src != currentWebView())
    return; // a background tab must not drive the browser
  const int sp = cmd.indexOf(QLatin1Char(' '));
  const QString name = sp < 0 ? cmd : cmd.left(sp);
  const QString arg = sp < 0 ? QString() : cmd.mid(sp + 1);
  const int n = stackedWidget->count();

  if (name == QLatin1String("tabnext") && n > 1) {
    tabBar->setCurrentIndex((tabBar->currentIndex() + 1) % n);
  } else if (name == QLatin1String("tabprev") && n > 1) {
    tabBar->setCurrentIndex((tabBar->currentIndex() + n - 1) % n);
  } else if (name == QLatin1String("tabnew")) {
    slotShortcutNewTab();
  } else if (name == QLatin1String("tabclose")) {
    slotShortcutCloseTab(stackedWidget->indexOf(src));
  } else if (name == QLatin1String("urlfocus")) {
    slotShortcutFocusUrl();
  } else if (name == QLatin1String("open")) {
    const QUrl u(arg);
    if (u.scheme() == QLatin1String("http") ||
        u.scheme() == QLatin1String("https"))
      addNewTab(u);
  } else if (name == QLatin1String("yank")) {
    QGuiApplication::clipboard()->setText(arg);
  } else if (name == QLatin1String("paste") ||
             name == QLatin1String("pastetab")) {
    const QString text = QGuiApplication::clipboard()->text().trimmed();
    if (text.isEmpty())
      return;
    const QUrl u = omnibox->resolve(text);
    if (name == QLatin1String("pastetab"))
      addNewTab(u);
    else
      src->load(u);
  }
}

void MainWindow::configureWebView(QWebEngineView *view) {
  view->settings()->setAttribute(QWebEngineSettings::JavascriptEnabled, true);
  view->settings()->setAttribute(QWebEngineSettings::PluginsEnabled, true);
  view->settings()->setAttribute(QWebEngineSettings::LocalStorageEnabled, true);
  view->settings()->setAttribute(
      QWebEngineSettings::JavascriptCanOpenWindows,
      true); // popups are handled by VimPage::createWindow
  view->settings()->setAttribute(
      QWebEngineSettings::JavascriptCanAccessClipboard, true);
  view->settings()->setAttribute(
      QWebEngineSettings::LocalContentCanAccessFileUrls, true);
  view->settings()->setAttribute(
      QWebEngineSettings::LocalContentCanAccessRemoteUrls, true);
  view->settings()->setAttribute(QWebEngineSettings::FullScreenSupportEnabled,
                                 true);
}

// void MainWindow::writeSettings() {
//   QWebEngineView *view = currentWebView();
//   if (!view)
//     return;
//   QString site = view->url().toString();
//   appSettings->setValue("site", site);
//   qDebug() << " write settings:" << site;
// }

void MainWindow::fullScreenRequested(QWebEngineView *view,
                                     QWebEngineFullScreenRequest request) {
  if (request.toggleOn()) {
    if (view != currentWebView()) { // a background tab must not take the screen
      request.reject();
      return;
    }
    if (!fullscreenView) // keep the state from before the first request
      prevState = windowState();
    fullscreenView = view;
    tabBar->hide();
    urlBar->hide();
    loadBar->hide();
    this->showFullScreen();
    updateDownloadBar(); // hidden while fullscreen, like the url bar
  } else if (fullscreenView && fullscreenView == view) {
    restoreChrome();
  }
  request.accept();
}

// The window half of leaving fullscreen. Safe to call twice.
void MainWindow::restoreChrome() {
  fullscreenView.clear();
  tabBar->show();
  urlBar->show();
  this->setWindowState(prevState);
  updateLoadIndicator();
  updateDownloadBar();
}

// Esc, tab switches and closing the tab all end up here. The chrome is
// restored first so that it comes back even if the page ignores the request.
void MainWindow::leaveFullscreen() {
  QPointer<QWebEngineView> v = fullscreenView;
  if (!v)
    return;
  restoreChrome();
  v->page()->triggerAction(QWebEnginePage::ExitFullScreen);
}

// Esc while a tab is fullscreen. This is an application wide filter instead of
// a QShortcut because a QShortcut can lose to the focused web view, which gets
// to accept the ShortcutOverride first. A filter sees the key before it does.
bool MainWindow::eventFilter(QObject *obj, QEvent *ev) {
  if (fullscreenView && rootStack && rootStack->currentIndex() == 0 &&
      (ev->type() == QEvent::ShortcutOverride ||
       ev->type() == QEvent::KeyPress)) {
    auto *ke = static_cast<QKeyEvent *>(ev);
    if (ke->key() == Qt::Key_Escape && ke->modifiers() == Qt::NoModifier) {
      if (ev->type() == QEvent::KeyPress)
        leaveFullscreen();
      ev->accept();
      return true;
    }
  }
  return QMainWindow::eventFilter(obj, ev);
}

void MainWindow::installShortcuts() {
  const ShortcutDef kShortcutTable[] = {
      {"quit", Qt::CTRL | Qt::Key_Q, &MainWindow::slotShortcutCtrlQ},
      {"back", Qt::CTRL | Qt::Key_Left, &MainWindow::slotShortcutBack},
      {"forward", Qt::CTRL | Qt::Key_Right, &MainWindow::slotShortcutForward},
      {"newTab", Qt::CTRL | Qt::Key_T, &MainWindow::slotShortcutNewTab},
      {"closeTab", Qt::CTRL | Qt::Key_W,
       &MainWindow::slotShortcutCloseCurrentTab},
      {"focusUrl", Qt::CTRL | Qt::Key_L, &MainWindow::slotShortcutFocusUrl},
      {"reload", Qt::CTRL | Qt::Key_R, &MainWindow::slotShortcutReload},
  };

  for (const auto &def : kShortcutTable) {
    const QByteArray name(def.name);
    ShortcutBinding &b = bindings[name];
    b.seq = def.seq;
    b.slot = def.slot;
    b.shortcut = new QShortcut(b.seq, this);
    connect(b.shortcut, &QShortcut::activated, this, b.slot);
    seqToName.insert(b.seq, name);
  }
}

// Rebind a named action at runtime
bool MainWindow::setShortcut(const QByteArray &name, const QKeySequence &seq) {
  auto it = bindings.find(name);
  if (it == bindings.end())
    return false;

  // Drop this action's previous binding.
  if (it->shortcut) {
    it->shortcut->deleteLater();
    it->shortcut = nullptr;
  }
  if (!it->seq.isEmpty())
    seqToName.remove(it->seq);

  // Take ownership of seq
  if (auto owner = seqToName.constFind(seq); owner != seqToName.constEnd()) {
    auto obIt = bindings.find(*owner);
    if (obIt != bindings.end()) {
      if (obIt->shortcut) {
        obIt->shortcut->deleteLater();
        obIt->shortcut = nullptr;
      }
      obIt->seq = QKeySequence();
    }
    seqToName.remove(seq);
  }

  it->seq = seq;
  if (!seq.isEmpty()) {
    it->shortcut = new QShortcut(seq, this);
    connect(it->shortcut, &QShortcut::activated, this, it->slot);
    seqToName.insert(seq, name);
  }
  return true;
}

QKeySequence MainWindow::shortcutFor(const QByteArray &name) const {
  auto it = bindings.constFind(name);
  return it == bindings.constEnd() ? QKeySequence() : it->seq;
}

void MainWindow::slotShortcutCtrlQ() {
  // writeSettings();
  QApplication::exit();
}

void MainWindow::slotShortcutBack() {
  if (QWebEngineView *view = currentWebView())
    view->page()->triggerAction(QWebEnginePage::Back);
}

void MainWindow::slotShortcutForward() {
  if (QWebEngineView *view = currentWebView())
    view->page()->triggerAction(QWebEnginePage::Forward);
}

void MainWindow::slotShortcutCloseTab(int idx) {
  if (idx < 0)
    idx = tabBar->currentIndex();
  if (idx < 0 || idx >= stackedWidget->count())
    return;
  if (stackedWidget->count() <= 1) {
    close();
    return;
  }
  QWidget *widget = stackedWidget->widget(idx);
  if (!widget)
    return;
  if (fullscreenView && fullscreenView.data() == widget)
    restoreChrome(); // the tab that owned the screen is going away
  stackedWidget->removeWidget(widget);
  tabBar->removeTab(idx);
  stackedWidget->setCurrentIndex(tabBar->currentIndex());
  widget->deleteLater();
}

void MainWindow::slotShortcutCloseCurrentTab() { slotShortcutCloseTab(-1); }

void MainWindow::slotShortcutFocusUrl() {
  urlBar->setFocus();
  urlBar->selectAll();
}

void MainWindow::slotShortcutReload() {
  if (QWebEngineView *view = currentWebView())
    view->reload();
}

void MainWindow::slotShortcutExitFullscreen() { leaveFullscreen(); }

QWebEngineView *MainWindow::currentWebView() const {
  return qobject_cast<QWebEngineView *>(stackedWidget->currentWidget());
}

void MainWindow::reloadStaleTabs(
    const std::function<bool(const QUrl &)> &pred) {
  if (startupClock.elapsed() > kLateReloadWindowMs)
    return; // next navigation picks the new environment up anyway
  for (int i = 0; i < stackedWidget->count(); ++i) {
    auto *v = qobject_cast<QWebEngineView *>(stackedWidget->widget(i));
    if (!v || v->property("envGen").toInt() >= envGen)
      continue;
    const QUrl u = v->page()->requestedUrl(); // url() is empty mid load
    if ((u.scheme() == "http" || u.scheme() == "https") && pred(u))
      v->reload();
  }
}

QStringList MainWindow::chooseFilesInTerminal(int mode,
                                              const QStringList &oldFiles,
                                              const QStringList &accept) {
  // QWebEnginePage::FileSelectionMode only names Open and OpenMultiple, but Qt
  // passes Chromiums other two chooser modes through the same argument (its own
  // chooseFiles() switches on them), numbered after those two
  constexpr int kOpenMultiple = QWebEnginePage::FileSelectOpenMultiple;
  constexpr int kUploadFolder = 2;
  constexpr int kSave = 3;

  if (!termChooser)
    return {};

  TermFileChooser::Request req;
  req.multiple = mode == kOpenMultiple;
  req.directory = mode == kUploadFolder;
  req.save = mode == kSave;
  if (req.save && !oldFiles.isEmpty()) // for a save the page proposes a name
    req.suggested = QFileInfo(oldFiles.first()).fileName();
  req.accept = accept;

  // The window-wide shortcuts would take keys the shell needs
  QList<std::pair<QPointer<QShortcut>, bool>> saved;
  for (const ShortcutBinding &b : std::as_const(bindings))
    if (b.shortcut) {
      saved.emplaceBack(b.shortcut, b.shortcut->isEnabled());
      b.shortcut->setEnabled(false);
    }

  const QStringList files = termChooser->choose(req);

  for (const auto &s : saved)
    if (s.first)
      s.first->setEnabled(s.second);
  return files;
}

namespace {
bool downloadActive(const QWebEngineDownloadRequest *d) {
  return d && (d->state() == QWebEngineDownloadRequest::DownloadRequested ||
               d->state() == QWebEngineDownloadRequest::DownloadInProgress);
}
constexpr int kDownloadNoteMs = 8000; // how long a success message stays
} // namespace

// Uses "downloadDir" in config.json, else xdg download folder, else home
// Empty only if nothing writable
QString MainWindow::downloadFolder() const {
  QString dir = optDownloadDir.trimmed();
  if (dir == QLatin1String("~") || dir.startsWith(QLatin1String("~/")))
    dir = QDir::homePath() + dir.mid(1);
  if (dir.isEmpty())
    dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);

  const auto usable = [](const QString &d) {
    return !d.isEmpty() && QDir().mkpath(d) && QFileInfo(d).isWritable();
  };
  if (usable(dir))
    return QDir(dir).absolutePath();
  qWarning() << "Download folder" << dir << "is not usable, trying $HOME";
  if (usable(QDir::homePath()))
    return QDir::homePath();
  return {};
}

void MainWindow::handleDownload(QWebEngineDownloadRequest *dl) {
  const QString dir = downloadFolder();
  if (dir.isEmpty()) {
    dl->cancel();
    showDownloadNote(QStringLiteral("Download failed: no writable folder"),
                     true);
    return;
  }

  QString name = QFileInfo(dl->downloadFileName()).fileName(); // no path parts
  if (name.isEmpty())
    name = QStringLiteral("download");

  // Dont overwrite
  const auto taken = [&](const QString &n) {
    if (QFileInfo::exists(QDir(dir).filePath(n)))
      return true;
    for (const auto &o : std::as_const(downloads))
      if (o && o->downloadDirectory() == dir && o->downloadFileName() == n)
        return true;
    return false;
  };
  if (taken(name)) {
    int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0 && name.left(dot).endsWith(QLatin1String(".tar")))
      dot -= 4; // keep .tar.gz together
    if (dot <= 0)
      dot = name.size(); // no extension, or a dotfile
    const QString base = name.left(dot), ext = name.mid(dot);
    for (int i = 1; i < 10000; ++i) {
      const QString cand =
          QStringLiteral("%1 (%2)%3").arg(base).arg(i).arg(ext);
      if (!taken(cand)) {
        name = cand;
        break;
      }
    }
  }

  dl->setDownloadDirectory(dir);
  dl->setDownloadFileName(name);

  connect(dl, &QWebEngineDownloadRequest::receivedBytesChanged, this,
          &MainWindow::updateDownloadBar);
  connect(dl, &QWebEngineDownloadRequest::totalBytesChanged, this,
          &MainWindow::updateDownloadBar);
  connect(dl, &QWebEngineDownloadRequest::stateChanged, this,
          [this, dl](QWebEngineDownloadRequest::DownloadState s) {
            const QString path =
                QDir(dl->downloadDirectory()).filePath(dl->downloadFileName());
            switch (s) {
            case QWebEngineDownloadRequest::DownloadCompleted:
              showDownloadNote(QStringLiteral("Saved: ") + path, false);
              break;
            case QWebEngineDownloadRequest::DownloadCancelled:
              showDownloadNote(QStringLiteral("Download cancelled: ") +
                                   dl->downloadFileName(),
                               false);
              break;
            case QWebEngineDownloadRequest::DownloadInterrupted:
              showDownloadNote(
                  QStringLiteral("Download failed: ") + dl->downloadFileName() +
                      QStringLiteral(" (") + dl->interruptReasonString() +
                      QLatin1Char(')'),
                  true);
              break;
            default:
              updateDownloadBar();
            }
          });

  downloads.append(dl);
  downloadNote.clear(); // a new download replaces the previous result
  downloadHideTimer->stop();
  dl->accept();
  updateDownloadBar();
}

// A result stays for a few seconds, an error until it is dismissed or the next
// download starts, because nobody is necessarily looking at the screen
void MainWindow::showDownloadNote(const QString &text, bool error) {
  downloadNote = text;
  downloadNoteError = error;
  if (error)
    downloadHideTimer->stop();
  else
    downloadHideTimer->start(kDownloadNoteMs);
  updateDownloadBar();
}

void MainWindow::updateDownloadBar() {
  if (!downloadBar)
    return;
  downloads.removeIf([](const QPointer<QWebEngineDownloadRequest> &p) {
    return !downloadActive(p.data());
  });

  const QFontMetrics fm(downloadLabel->font());
  const int avail = qMax(200, width() - 260); // leaves room for bar + button
  const auto setText = [&](const QString &t) {
    downloadLabel->setText(fm.elidedText(t, Qt::ElideMiddle, avail));
  };

  if (!downloads.isEmpty()) {
    downloadHideTimer->stop();
    const QWebEngineDownloadRequest *d = downloads.last();
    const auto mb = [](qint64 b) {
      return QString::number(b / 1048576.0, 'f', 1);
    };
    QString t = QStringLiteral("Downloading %1").arg(d->downloadFileName());
    if (d->totalBytes() > 0)
      t += QStringLiteral("  %1 / %2 MB")
               .arg(mb(d->receivedBytes()), mb(d->totalBytes()));
    else
      t += QStringLiteral("  %1 MB").arg(mb(d->receivedBytes()));
    if (downloads.size() > 1)
      t += QStringLiteral("  (+%1 more)").arg(downloads.size() - 1);
    setText(t);
    downloadLabel->setStyleSheet(QString());
    if (d->totalBytes() > 0) {
      downloadProgress->setRange(0, 100);
      downloadProgress->setValue(
          int(d->receivedBytes() * 100 / d->totalBytes()));
    } else {
      downloadProgress->setRange(0, 0); // size unknown, busy indicator
    }
    downloadProgress->show();
    downloadButton->setText(QStringLiteral("Cancel"));
  } else if (!downloadNote.isEmpty()) {
    setText(downloadNote);
    downloadLabel->setStyleSheet(
        downloadNoteError ? QStringLiteral("color: #e74c3c; font-weight: bold;")
                          : QString());
    downloadProgress->hide();
    downloadButton->setText(QStringLiteral("Dismiss"));
  } else {
    downloadBar->hide();
    return;
  }
  downloadBar->setVisible(!urlBar->isHidden()); // not while fullscreen
}

void MainWindow::addNewTab(const QUrl &url) {
  QWebEngineView *webView = createTab();
  if (!url.isEmpty())
    webView->load(url);
}

// Closing from window.close(), as the sign-in popups do when they are done
void MainWindow::closeTabFromPage(QWebEngineView *view,
                                  QWebEngineView *opener) {
  if (stackedWidget->indexOf(view) < 0 || stackedWidget->count() < 2)
    return; // a page must not be able to quit the browser
  if (view == currentWebView() && opener) {
    const int oi = stackedWidget->indexOf(opener);
    if (oi >= 0)
      tabBar->setCurrentIndex(oi); // back to the page that opened the popup
  }
  slotShortcutCloseTab(stackedWidget->indexOf(view));
}

// Builds a tab and returns it without loading anything. opener is the tab
// that asked for it (popup), activate = false for background tabs
QWebEngineView *MainWindow::createTab(QWebEngineView *opener, bool activate) {
  QWebEngineView *webView = new QWebEngineView(stackedWidget);
  VimPage::ChooseFn choose; // empty, the page opens Qts own file dialog
  if (termChooser)
    choose = [this](int mode, const QStringList &oldFiles,
                    const QStringList &accept) {
      return chooseFilesInTerminal(mode, oldFiles, accept);
    };
  VimPage::CreateFn create =
      [this, webView](QWebEnginePage::WebWindowType type) -> QWebEnginePage * {
    const bool bg = type == QWebEnginePage::WebBrowserBackgroundTab;
    return createTab(webView, !bg)->page();
  };
  webView->setPage(new VimPage(
      profile, vimToken,
      [this, webView](const QString &cmd) { vimCommand(webView, cmd); },
      std::move(choose), std::move(create), webView));
  configureWebView(webView);

  connect(webView, &QWebEngineView::loadStarted, this,
          [this, webView] { webView->setProperty("envGen", envGen); });

  connect(webView->page(), &QWebEnginePage::fullScreenRequested, this,
          [this, webView](QWebEngineFullScreenRequest r) {
            fullScreenRequested(webView, std::move(r));
          });

  QPointer<QWebEngineView> op(opener);
  connect(webView->page(), &QWebEnginePage::windowCloseRequested, this,
          [this, webView, op] { closeTabFromPage(webView, op.data()); });

  int idx = stackedWidget->addWidget(webView);
  tabBar->addTab("New Tab");
  if (activate) {
    tabBar->setCurrentIndex(idx);
    stackedWidget->setCurrentIndex(idx);
  }

  connect(webView, &QWebEngineView::titleChanged, this,
          [this, webView](const QString &) { refreshTabText(webView); });

  connect(webView, &QWebEngineView::loadStarted, this, [this, webView] {
    webView->setProperty("loading", true);
    webView->setProperty("progress", 0);
    refreshTabText(webView);
    if (webView == currentWebView())
      updateLoadIndicator();
  });
  connect(webView, &QWebEngineView::loadProgress, this, [this, webView](int p) {
    webView->setProperty("progress", p);
    if (webView == currentWebView())
      updateLoadIndicator();
  });
  connect(webView, &QWebEngineView::loadFinished, this, [this, webView](bool) {
    webView->setProperty("loading", false);
    refreshTabText(webView);
    if (webView == currentWebView())
      updateLoadIndicator();
  });

  connect(webView, &QWebEngineView::urlChanged, this,
          [this, webView](const QUrl &newUrl) {
            if (webView == currentWebView()) {
              urlBar->setText(newUrl.toString());
              if (webView->property("selectUrlBar").toBool()) {
                webView->setProperty("selectUrlBar", false);
                urlBar->setFocus();
                urlBar->selectAll();
              }
            }
          });

  return webView;
}

namespace {
constexpr int kExtensionStartupGraceMs = 2000;

int loadExtensions(const QString &path, QWebEngineExtensionManager *extMgr) {
  const QDir baseDir(path);
  if (QFileInfo::exists(baseDir.absoluteFilePath("manifest.json"))) {
    extMgr->loadExtension(baseDir.absolutePath());
    return 1; // Dont bother scanning inside of extensions
  }
  int n = 0;
  for (const QFileInfo &d :
       baseDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
    if (QFileInfo::exists(
            QDir(d.absoluteFilePath()).absoluteFilePath("manifest.json"))) {
      extMgr->loadExtension(d.absoluteFilePath());
      ++n;
    }
  }
  return n;
}
} // namespace

void MainWindow::updateLoadIndicator() {
  QWebEngineView *v = currentWebView();
  const bool loading = v && v->property("loading").toBool();
  if (loading)
    loadBar->setValue(
        qMax(5, v->property("progress").toInt())); // always visible
  loadBar->setVisible(loading && !urlBar->isHidden());
}

void MainWindow::refreshTabText(QWebEngineView *view) {
  const int idx = stackedWidget->indexOf(view);
  if (idx < 0)
    return;
  // A tab restored from the last session has not loaded yet, so it has no
  // title of its own: use the one saved with the session, else its host
  QString t = view->title();
  if (!t.isEmpty()) {
    view->setProperty("pendingTitle", QVariant()); // the real one has arrived
  } else {
    t = view->property("pendingTitle").toString();
  }
  if (t.isEmpty()) {
    const QUrl pu = view->property("pendingUrl").toUrl();
    if (pu.isValid() && !pu.isEmpty())
      t = pu.host().isEmpty() ? pu.toString() : pu.host();
  }
  if (t.isEmpty())
    t = QStringLiteral("New Tab");
  t = t.left(20);
  if (view->property("loading").toBool())
    t.prepend(QStringLiteral("… "));
  tabBar->setTabText(idx, t);
}

MainWindow::MainWindow() : QMainWindow() {
  loadConfig();

  // Extensions added with fbbrowser --install-extension are here
  // The launcher passes the folder in FBBROWSER_EXTENSIONS_DIR so both agree
  {
    const QString env = qEnvironmentVariable("FBBROWSER_EXTENSIONS_DIR");
    const QString userExtDir = env.isEmpty()
                                   ? QStandardPaths::writableLocation(
                                         QStandardPaths::AppDataLocation) +
                                         QStringLiteral("/extensions")
                                   : env;
    if (!userExtDir.isEmpty() && !optExtensionDirs.contains(userExtDir))
      optExtensionDirs.prepend(userExtDir);
  }

  // Extensions dont load in OTR profile, and default is OTR
  // Profiles with storage name is persistent
  profile = new QWebEngineProfile(QStringLiteral("fbbrowser"), this);
  QWebEngineExtensionManager *extMgr = profile->extensionManager();

  connect(profile, &QWebEngineProfile::downloadRequested, this,
          &MainWindow::handleDownload);

  // appSettings = new QSettings(this);

  if (!optProxyHost.isEmpty()) {
    qDebug() << "Setting proxy to" << optProxyHost << ":" << optProxyPort;
    QNetworkProxy proxy;
    proxy.setType(QNetworkProxy::HttpProxy);
    proxy.setHostName(optProxyHost);
    proxy.setPort(optProxyPort);
    QNetworkProxy::setApplicationProxy(proxy);
  }

  omnibox = new Omnibox(optSearchUrl, optTldUpdate, this);
  omnibox->start();

  if (optWidth) {
    resize(optWidth, optHeight);
  }

  QWidget *mainContainer = new QWidget(this);
  QVBoxLayout *layout = new QVBoxLayout(mainContainer);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);

  urlBar = new QLineEdit(this);
  urlBar->setPlaceholderText("Enter URL");

  connect(urlBar, &QLineEdit::returnPressed, this, [this]() {
    loadUrl(omnibox->resolve(urlBar->text()));
    if (QWebEngineView *view = currentWebView())
      view->setFocus();
  });

  loadBar = new QProgressBar(this);
  loadBar->setRange(0, 100);
  loadBar->setTextVisible(false);
  loadBar->setFixedHeight(3);
  loadBar->hide();

  stackedWidget = new QStackedWidget(this);

  tabBar = new QTabBar(this);
  tabBar->setTabsClosable(true);
  tabBar->setMovable(true);

  connect(tabBar, &QTabBar::tabMoved, this, [this](int from, int to) {
    QWidget *w = stackedWidget->widget(from);
    if (!w)
      return;
    // removeWidget does not destroy the widget, insertWidget readds it
    stackedWidget->removeWidget(w);
    stackedWidget->insertWidget(to, w);
    // The current tab may have shifted, realign both stacks
    stackedWidget->setCurrentIndex(tabBar->currentIndex());
    if (QWebEngineView *view = currentWebView())
      urlBar->setText(view->url().toString());
  });

  layout->addWidget(tabBar);
  layout->addWidget(urlBar);
  layout->addWidget(loadBar);
  layout->addWidget(stackedWidget);

  // Download strip: sits under the page, only visible while a download runs or
  // has something to report (see updateDownloadBar)
  downloadBar = new QWidget(this);
  downloadBar->setAttribute(Qt::WA_StyledBackground, true);
  downloadBar->setObjectName(QStringLiteral("downloadBar"));
  downloadBar->setStyleSheet(
      QStringLiteral("#downloadBar { border-top: 1px solid palette(mid); }"));
  auto *dlLayout = new QHBoxLayout(downloadBar);
  dlLayout->setContentsMargins(8, 3, 8, 3);
  downloadLabel = new QLabel(downloadBar);
  // Ignored: a long file name must never widen the window
  downloadLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  downloadProgress = new QProgressBar(downloadBar);
  downloadProgress->setTextVisible(false);
  downloadProgress->setFixedSize(140, 10);
  downloadButton = new QPushButton(downloadBar);
  downloadButton->setFocusPolicy(Qt::NoFocus); // keep keys on the page
  dlLayout->addWidget(downloadLabel, 1);
  dlLayout->addWidget(downloadProgress);
  dlLayout->addWidget(downloadButton);
  layout->addWidget(downloadBar);
  downloadBar->hide();

  downloadHideTimer = new QTimer(this);
  downloadHideTimer->setSingleShot(true);
  connect(downloadHideTimer, &QTimer::timeout, this, [this] {
    downloadNote.clear();
    updateDownloadBar();
  });
  connect(downloadButton, &QPushButton::clicked, this, [this] {
    bool cancelled = false;
    for (const auto &d : std::as_const(downloads))
      if (downloadActive(d.data())) {
        d->cancel();
        cancelled = true;
      }
    if (!cancelled) { // nothing running: this is "Dismiss"
      downloadNote.clear();
      downloadHideTimer->stop();
    }
    updateDownloadBar();
  });

  // The file chooser terminal covers the whole window by becoming the other
  // page of this stack; the tab logic only ever sees stackedWidget
  rootStack = new QStackedWidget(this);
  rootStack->addWidget(mainContainer);
  setCentralWidget(rootStack);

  if (optFileChooser == QLatin1String("terminal")) {
    const QString problem = TermFileChooser::helperProblem();
    if (problem.isEmpty()) {
      TermFileChooser::Options o;
      o.shell = optChooserShell;
      o.fontFamily = optChooserFont;
      o.fontSize = optChooserFontSize;
      termChooser = std::make_unique<TermFileChooser>(rootStack, std::move(o));
    } else {
      qWarning().noquote()
          << "fileChooser is \"terminal\" but the chooser scripts are unusable:"
          << problem << "- using the built-in dialog";
    }
  } else if (optFileChooser != QLatin1String("builtin")) {
    qWarning() << "Unknown fileChooser" << optFileChooser
               << "(use \"builtin\" or \"terminal\"). Using builtin";
  }

  connect(tabBar, &QTabBar::currentChanged, this, [this](int i) {
    if (i >= 0 && i < stackedWidget->count())
      stackedWidget->setCurrentIndex(i);
    // Fullscreen belongs to the tab that asked for it
    if (fullscreenView && fullscreenView != currentWebView())
      leaveFullscreen();
    if (QWebEngineView *view = currentWebView())
      urlBar->setText(view->url().toString());
    else
      urlBar->clear();
  });

  connect(tabBar, &QTabBar::tabCloseRequested, this,
          &MainWindow::slotShortcutCloseTab);

  installShortcuts();
  qApp->installEventFilter(this); // Esc out of fullscreen, see eventFilter
  vimToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
  installVimKeys();

  // config.json "userAgent" wins; otherwise the engine's own UA without the
  // QtWebEngine token (see cleanedUserAgent)
  profile->setHttpUserAgent(optUserAgent.isEmpty()
                                ? cleanedUserAgent(profile->httpUserAgent())
                                : optUserAgent);

  startupClock.start();

  if (adblock) {
    adblockMgr = new AdBlockManager(adblockCfg, profile, this);
    profile->setUrlRequestInterceptor(adblockMgr->interceptor());
    const auto settle = [this] {
      adblockSettled = true;
      loadStartupUrl();
    };
    connect(adblockMgr, &AdBlockManager::settled, this, settle);
    connect(adblockMgr, &AdBlockManager::scriptsInstalled, this, [this] {
      ++envGen;
      reloadStaleTabs([this](const QUrl &u) {
        return adblockCfg.scriptletHosts.contains(u.host().toLower());
      });
    });
    QTimer::singleShot(kAdblockStartupGraceMs, this, settle);
    adblockMgr->start();
  } else {
    adblockSettled = true;
  }

  addNewTab(); // usable window right away, the startup URL loads into this tab

  if (!extMgr) {
    qWarning() << "Extensions unavailable as extensionManager returned null";
  } else {
    connect(extMgr, &QWebEngineExtensionManager::loadFinished, this,
            [this, extMgr](const QWebEngineExtensionInfo &i) {
              if (!i.isLoaded())
                qWarning() << "Failed to load extension" << i.path() << ":"
                           << i.error();
              else
                extMgr->setExtensionEnabled(i, true);
              if (pendingExts > 0 && --pendingExts == 0) {
                ++envGen;
                loadStartupUrl();
                reloadStaleTabs([](const QUrl &) { return true; });
              }
            });

    for (const QString &d : optExtensionDirs)
      pendingExts += loadExtensions(d, extMgr);

    if (pendingExts > 0)
      QTimer::singleShot(kExtensionStartupGraceMs, this, [this] {
        extsGaveUp = true; // stop waiting, but keep counting real arrivals
        loadStartupUrl();
      });
  }
  QTimer::singleShot(0, this, &MainWindow::loadStartupUrl);
}

MainWindow::~MainWindow() {
  if (optSessionRestore)
    saveSession();
  while (stackedWidget->count() > 0) {
    QWidget *w = stackedWidget->widget(0);
    stackedWidget->removeWidget(w);
    delete w;
  }
  profile->setUrlRequestInterceptor(nullptr);
}

void MainWindow::loadUrl(const QUrl &url) {
  if (url.isEmpty()) {
    qWarning() << "loadUrl: empty URL ignored";
    return;
  }
  startupLoaded = true; // a user navigation beats the startup URL
  if (stackedWidget->count() == 0) {
    addNewTab(url);
  } else if (QWebEngineView *view = currentWebView()) {
    view->load(url);
  }
}

QString MainWindow::sessionPath() const {
  if (!profile || profile->persistentStoragePath().isEmpty())
    return {};
  return profile->persistentStoragePath() + QStringLiteral("/session.json");
}

void MainWindow::saveSession() {
  const QString path = sessionPath();
  if (path.isEmpty())
    return;

  QJsonArray tabs;
  QJsonArray titles; // parallel to tabs, shown for tabs that are not loaded yet
  int savedCurrent = 0;
  const int currentIdx = tabBar->currentIndex();

  for (int i = 0; i < stackedWidget->count(); ++i) {
    auto *v = qobject_cast<QWebEngineView *>(stackedWidget->widget(i));
    if (!v)
      continue;

    QUrl u;
    const QVariant pu = v->property("pendingUrl");
    if (pu.isValid() && pu.toUrl().isValid())
      u = pu.toUrl();
    if (u.isEmpty())
      u = v->page()->requestedUrl();
    if (u.isEmpty())
      u = v->url();
    if (u.isEmpty() || u == QUrl("about:blank"))
      continue;

    if (i == currentIdx)
      savedCurrent = tabs.size();
    tabs.append(u.toString());
    QString title = v->title();
    if (title.isEmpty()) // never loaded this run: keep what was saved before
      title = v->property("pendingTitle").toString();
    titles.append(title);
  }
  if (savedCurrent >= tabs.size())
    savedCurrent = qMax(0, tabs.size() - 1);

  QJsonObject root;
  root.insert("currentIndex", savedCurrent);
  root.insert("tabs", tabs);
  root.insert("titles", titles);

  QSaveFile f(path);
  if (f.open(QIODevice::WriteOnly)) {
    f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    f.commit();
  }
}

bool MainWindow::restoreSession() {
  const QString path = sessionPath();
  if (path.isEmpty())
    return false;
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly))
    return false;
  const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();

  QStringList urls;
  QStringList titles; // parallel to urls, "" for sessions saved without titles
  const QJsonArray tabArray = root.value(QStringLiteral("tabs")).toArray();
  const QJsonArray titleArray = root.value(QStringLiteral("titles")).toArray();
  for (int ai = 0; ai < tabArray.size(); ++ai) {
    const QJsonValue val = tabArray.at(ai);
    if (!val.isString())
      continue;
    const QString s = val.toString();
    if (s.isEmpty())
      continue;
    const QUrl u(s);
    if (!u.isValid() || u.scheme().isEmpty())
      continue;
    if (u.toString() == QLatin1String("about:blank"))
      continue;
    urls << s;
    titles << titleArray.at(ai).toString();
  }
  if (urls.isEmpty())
    return false;

  const int savedIdx = qBound(
      0, root.value(QStringLiteral("currentIndex")).toInt(0), urls.size() - 1);

  // The constructor already created an empty first tab, so reuse it
  QWebEngineView *first = currentWebView();
  if (!first)
    return false;

  for (int i = 0; i < urls.size(); ++i) {
    QWebEngineView *v = (i == 0) ? first : createTab(nullptr, false);
    const QUrl u(urls[i]);
    v->setProperty("envGen", envGen);
    v->setProperty("pendingTitle", titles[i]);
    if (i == savedIdx) {
      v->load(u); // what the user is looking at: load now
    } else {
      v->setProperty("pendingUrl", u); // lazy, load on first activation
    }
    refreshTabText(v);
  }

  if (savedIdx != 0)
    tabBar->setCurrentIndex(savedIdx);

  // Promote any lazily created tab the first time it is shown
  connect(tabBar, &QTabBar::currentChanged, this, [this](int i) {
    auto *v = qobject_cast<QWebEngineView *>(stackedWidget->widget(i));
    if (!v)
      return;
    const QVariant pu = v->property("pendingUrl");
    if (pu.isValid() && pu.toUrl().isValid()) {
      v->setProperty("pendingUrl", QVariant()); // load exactly once
      v->load(pu.toUrl());
    }
  });

  return true;
}

void MainWindow::loadStartupUrl() {
  if (startupLoaded)
    return;
  if (pendingExts > 0 && !extsGaveUp) // capped by a timer
    return;

  if (optSessionRestore && !sessionRestoreTried &&
      qApp->arguments().size() <= 1) {
    sessionRestoreTried = true;
    if (restoreSession()) {
      startupLoaded = true;
      return;
    }
  }
  sessionRestoreTried = true;

  QUrl url = omnibox->resolve(optStartupUrl);
  if (url.isEmpty()) {
    qWarning() << "startup URL is empty or unresolvable:" << optStartupUrl;
    url = omnibox->resolve(QStringLiteral("https://duckduckgo.com/"));
  }
  if (url.isEmpty())
    return; // nothing to load, dont mark as done so a later event retries
  // only hosts that get list derived scriptlets care
  if (!adblockSettled &&
      adblockCfg.scriptletHosts.contains(url.host().toLower()))
    return;
  startupLoaded = true;
  loadUrl(url);
  if (auto *v = currentWebView())
    v->setProperty("selectUrlBar", true);
}

void MainWindow::slotShortcutNewTab() {
  addNewTab(omnibox->resolve(optStartupUrl));
  if (auto *v = currentWebView())
    v->setProperty("selectUrlBar", true);
}

void MainWindow::loadConfig() {
  optStartupUrl = QStringLiteral("https://duckduckgo.com/"); // Default homepage
  adblockCfg.download = true;
  adblockCfg.lists = AdBlockConfig::defaultLists();
  adblockCfg.cacheDir = AdBlockConfig::defaultCacheDir();
  adblockCfg.resourcesUrl = AdBlockConfig::defaultResourcesUrl();
  adblockCfg.scriptletHosts = AdBlockConfig::defaultScriptletHosts();

  const bool haveUrlInCmdLine = qApp->arguments().size() > 1;
  if (haveUrlInCmdLine)
    optStartupUrl = qApp->arguments()[1];

  QFile configFile("config.json");
  if (!configFile.open(QIODevice::ReadOnly)) {
    qWarning() << "Could not open config.json";
    return;
  }
  QJsonParseError parseErr;
  const QJsonObject o =
      QJsonDocument::fromJson(configFile.readAll(), &parseErr).object();
  if (parseErr.error != QJsonParseError::NoError) {
    qWarning() << "JSON parse error" << parseErr.errorString();
    return;
  }

  const auto isHttpUrl = [](const QString &s) {
    return s.startsWith("https://") || s.startsWith("http://");
  };

  const auto mkPathValidator = [](const char *missingMsg) {
    return [missingMsg](QString p) -> std::optional<QString> {
      if (p == "~" || p.startsWith("~/"))
        p = QDir::homePath() + p.mid(1);
      p = QDir(p).absolutePath();
      if (!QDir(p).exists())
        qWarning() << missingMsg << p;
      return p;
    };
  };

  if (!haveUrlInCmdLine)
    readOpt(o, "url", optStartupUrl);
  readOpt(o, "width", optWidth);
  readOpt(o, "height", optHeight);
  readOpt(o, "proxyHost", optProxyHost);
  readOpt(o, "proxyPort", optProxyPort);
  readOpt(o, "adblock", adblock);
  readOpt(o, "adblockDownload", adblockCfg.download);
  readOpt(o, "searchUrl",
          optSearchUrl); // e.g. "https://www.google.com/search?q=%s"
  readOpt(o, "tldUpdate", optTldUpdate);
  readOpt(o, "userAgent", optUserAgent);
  readOpt(o, "fileChooser", optFileChooser);
  readOpt(o, "chooserShell", optChooserShell);
  readOpt(o, "chooserFont", optChooserFont);
  readOpt(o, "chooserFontSize", optChooserFontSize);
  readOpt(o, "downloadDir", optDownloadDir); // default ~/Downloads
  readOpt(o, "sessionRestore", optSessionRestore);
  readOpt(o, "vimKeys", optVimKeys);
  readStringArray(
      o, "vimKeysDisabledHosts", optVimDisabledHosts,
      [](QString s) -> std::optional<QString> {
        s = s.trimmed().toLower();
        if (s.isEmpty())
          return std::nullopt;
        return std::optional<QString>(std::move(s));
      },
      "hostnames");

  if (auto it = o.constFind(QLatin1String("adblockTtlHours"));
      it != o.constEnd()) {
    if (it->isDouble())
      adblockCfg.ttlHours = qMax(1, it->toInt());
    else
      qWarning() << "Expected adblockTtlHours to be an int. Ignoring";
  }

  if (auto it = o.constFind(QLatin1String("adblockResources"));
      it != o.constEnd()) {
    if (!it->isString()) {
      qWarning() << "Expected adblockResources to be a string. Ignoring";
    } else {
      const QString u = it->toString();
      if (u.isEmpty() || isHttpUrl(u))
        adblockCfg.resourcesUrl = u;
      else
        qWarning() << "Ignoring adblockResources that is not an http(s) URL:"
                   << u;
    }
  }

  readStringArray(
      o, "adblockScriptletHosts", adblockCfg.scriptletHosts,
      [](QString s) -> std::optional<QString> {
        s = s.trimmed().toLower();
        if (s.isEmpty())
          return std::nullopt;
        return std::optional<QString>(std::move(s));
      },
      "hostnames");

  readStringArray(
      o, "adblockLists", adblockCfg.lists,
      [isHttpUrl](const QString &s) -> std::optional<QString> {
        if (isHttpUrl(s))
          return s;
        qWarning() << "Ignoring adblock list that is not an http(s) URL:" << s;
        return std::nullopt;
      },
      "http(s) URLs");

  readStringArray(o, "adblockDirs", adblockCfg.localDirs,
                  mkPathValidator("adblock directory does not exist (yet):"),
                  "paths");

  readStringArray(o, "extensionDirs", optExtensionDirs,
                  mkPathValidator("Extension directories do not exist: "),
                  "paths");
}
