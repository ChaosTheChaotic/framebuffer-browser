#include "displayscale.hh"
#include "idleinhibitor.hh"
#include "mainwindow.hh"
#include "vtguard.hh"
#include <QByteArray>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QtWebEngineCore/qtwebenginecoreglobal.h>
#include <cstdio>
#include <cstring>
#include <optional>
#include <qapplication.h>
#include <qpa/qplatformnativeinterface.h>

// Shut down evdev before qt to not segfault
static void shutdownEvdevTouch() {
  QObject *integration = QGuiApplication::platformNativeInterface();
  if (!integration) {
    qWarning("shutdownEvdevTouch: no platform integration object");
    return;
  }

  // Deleting a child mutates the parents own list
  const QObjectList kids = integration->children();
  bool found = false;
  for (QObject *o : kids) {
    // typeid() on a polymorphic object gives its real cc type, so this works
    // even though the class has no Q_OBJECT (className() would say "QObject")
    if (std::strstr(typeid(*o).name(), "QEvdevTouchManager")) {
      delete o; // joins the touch thread while qApp is still alive
      found = true;
    }
  }
  if (!found) {
    qWarning("shutdownEvdevTouch: no QEvdevTouchManager among %lld children:",
             (long long)kids.size());
    for (QObject *o : kids)
      qWarning("  %s", typeid(*o).name());
  }

  // The handler queued deleteLater() for its device on this thread
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

// "auto" / "" / 0 -> nullopt (detect), a positive number -> that factor
// ok is cleared for anything else, so a typo is reported instead of ignored
static std::optional<double> parseScale(const QString &text, bool &ok) {
  ok = true;
  const QString t = text.trimmed().toLower();
  if (t.isEmpty() || t == QLatin1String("auto"))
    return std::nullopt;
  bool num = false;
  const double v = t.toDouble(&num);
  if (!num || v < 0 || v > 8) {
    ok = false;
    return std::nullopt;
  }
  return v > 0 ? std::optional<double>(v) : std::nullopt;
}

// Must run before QApplication
// Qt reads QT_SCALE_FACTOR once, while it is being constructed
// Precedence is QT_SCALE_FACTOR / QT_SCREEN_SCALE_FACTORS (Qts own, untouched)
// > FBBROWSER_SCALE > "scale" in config.json > detection Detection only runs on
// eglfs/linuxfb as we are told the size on anything else
static void applyDisplayScale() {
  if (qEnvironmentVariableIsSet("QT_SCALE_FACTOR") ||
      qEnvironmentVariableIsSet("QT_SCREEN_SCALE_FACTORS"))
    return;

  std::optional<double> factor;
  QString why;
  bool ok = true;

  if (qEnvironmentVariableIsSet("FBBROWSER_SCALE")) {
    factor = parseScale(qEnvironmentVariable("FBBROWSER_SCALE"), ok);
    if (!ok)
      qWarning("FBBROWSER_SCALE must be \"auto\" or a number. Ignoring");
    else if (factor)
      why = QStringLiteral("FBBROWSER_SCALE");
  }

  if (!factor && ok) {
    QFile f(QStringLiteral("config.json")); // the launcher cds to its folder
    if (f.open(QIODevice::ReadOnly)) {
      const QJsonValue v = QJsonDocument::fromJson(f.readAll())
                               .object()
                               .value(QLatin1String("scale"));
      if (v.isDouble())
        factor = parseScale(QString::number(v.toDouble()), ok);
      else if (v.isString())
        factor = parseScale(v.toString(), ok);
      if (!ok)
        qWarning("config.json: scale must be \"auto\" or a number. Ignoring");
      else if (factor)
        why = QStringLiteral("config.json");
    }
  }

  if (!factor) {
    const QByteArray platform = qgetenv("QT_QPA_PLATFORM");
    if (!platform.startsWith("eglfs") && !platform.startsWith("linuxfb"))
      return;
    const auto d = displayscale::probe();
    if (!d) {
      qInfo("display scale: no connected display found in sysfs, using 1");
      return;
    }
    const displayscale::Decision r = displayscale::decide(*d);
    factor = r.factor;
    why = QStringLiteral("auto: ") + QString::fromStdString(r.why);
  }

  qputenv("QT_SCALE_FACTOR", QByteArray::number(*factor, 'g', 4));
  qInfo().noquote() << "display scale:" << *factor << "(" << why << ")";
}

int main(int argc, char *argv[]) {
  if (argc == 2 && std::strcmp(argv[1], "--chromium-version") == 0) {
    std::puts(qWebEngineChromiumVersion());
    return 0;
  }
  // What detection sees, without starting Qt
  // Ignores config and environment
  if (argc == 2 && std::strcmp(argv[1], "--display-scale") == 0) {
    const auto d = displayscale::probe();
    if (!d) {
      std::puts("no connected display found in /sys/class/drm");
      return 1;
    }
    const auto r = displayscale::decide(*d);
    std::printf("%g  (%s)\n", r.factor, r.why.c_str());
    return 0;
  }
  applyDisplayScale();
  QGuiApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
  QApplication app(argc, argv);
  app.setApplicationName(QStringLiteral("framebuffer-browser"));
  app.setOrganizationDomain(QStringLiteral("framebuffer-browser"));

  VtGuard vtGuard;

  IdleInhibitor idleInhibitor;

  int rc;
  {
    MainWindow window;
    window.show();
    rc = app.exec();
  }

  shutdownEvdevTouch();
  return rc;
}
