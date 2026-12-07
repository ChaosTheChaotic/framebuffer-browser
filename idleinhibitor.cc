#include "idleinhibitor.hh"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDebug>

IdleInhibitor::IdleInhibitor(QObject *parent) : QObject(parent) {
  QDBusConnection bus = QDBusConnection::systemBus();
  if (!bus.isConnected()) {
    qInfo() << "idle inhibitor: no system bus, skipping";
    return;
  }
  QDBusMessage msg = QDBusMessage::createMethodCall(
      QStringLiteral("org.freedesktop.login1"),
      QStringLiteral("/org/freedesktop/login1"),
      QStringLiteral("org.freedesktop.login1.Manager"),
      QStringLiteral("Inhibit"));
  msg << QStringLiteral("idle")
      << QStringLiteral("fbbrowser")
      << QStringLiteral("Browser is active")
      << QStringLiteral("block");
  const QDBusMessage reply = bus.call(msg);
  if (reply.type() != QDBusMessage::ReplyMessage ||
      reply.arguments().isEmpty()) {
    qInfo() << "idle inhibitor: logind Inhibit failed:"
            << reply.errorMessage();
    return;
  }
  fd_ = reply.arguments().first().value<QDBusUnixFileDescriptor>();
  if (!fd_.isValid()) {
    qWarning() << "idle inhibitor: logind returned an invalid fd";
    return;
  }
  qInfo() << "idle inhibitor: holding logind idle lock";
}

// Closing fd_ releases the inhibitor. QDBusUnixFileDescriptor does that in
// its destructor, so the default destructor is correct.
IdleInhibitor::~IdleInhibitor() = default;
