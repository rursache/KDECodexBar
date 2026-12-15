#include "Provider.h"
#include <QDir>
#include <QStandardPaths>
#include <QtGlobal>

Provider::Provider(ProviderID id, QObject *parent)
    : QObject(parent), m_id(id), m_state(ProviderState::Active) {}

ProviderID Provider::id() const { return m_id; }

QString Provider::name() const {
  switch (m_id) {
  case ProviderID::Codex:
    return "Codex";
  case ProviderID::Claude:
    return "Claude";
  case ProviderID::Gemini:
    return "Gemini";
  case ProviderID::Antigravity:
    return "Antigravity";
  default:
    return "Unknown";
  }
}

ProviderState Provider::state() const { return m_state; }

UsageSnapshot Provider::snapshot() const { return m_snapshot; }

void Provider::setSnapshot(const UsageSnapshot &snapshot) {
  m_snapshot = snapshot;
  emit dataChanged();
}

void Provider::setState(ProviderState state) {
  if (m_state != state) {
    m_state = state;
    emit stateChanged(state);
  }
}

QString Provider::formatResetDuration(const QDateTime &resetDt) {
  if (!resetDt.isValid()) {
    return {};
  }
  const qint64 secsLeft = QDateTime::currentDateTimeUtc().secsTo(resetDt.toUTC());
  if (secsLeft <= 0) {
    return {};
  }
  const qint64 days = secsLeft / 86400;
  const qint64 hours = (secsLeft % 86400) / 3600;
  const qint64 mins = (secsLeft % 3600) / 60;
  if (days > 0) {
    return QString("Resets in %1d %2h").arg(days).arg(hours);
  }
  if (hours > 0) {
    return QString("Resets in %1h %2m").arg(hours).arg(mins);
  }
  return QString("Resets in %1m").arg(qMax<qint64>(1, mins));
}

QString Provider::findCliExecutable(const QString &name, const QStringList &extraDirs) {
  QString found = QStandardPaths::findExecutable(name);
  if (!found.isEmpty()) {
    return found;
  }

  const QString home = QDir::homePath();
  QStringList searchPaths = extraDirs;
  searchPaths << home + "/.local/bin"
              << home + "/.npm/bin"
              << home + "/.local/share/mise/shims"
              << home + "/.cargo/bin"
              << "/home/linuxbrew/.linuxbrew/bin"
              << "/usr/local/bin";
  return QStandardPaths::findExecutable(name, searchPaths);
}
