#pragma once

#include <QDBusUnixFileDescriptor>
#include <QObject>

// Holds a logind "idle" inhibitor for the lifetime of the object
class IdleInhibitor : public QObject {
  Q_OBJECT
public:
  explicit IdleInhibitor(QObject *parent = nullptr);
  ~IdleInhibitor() override;
  bool active() const { return fd_.isValid(); }

private:
  QDBusUnixFileDescriptor fd_;
};
