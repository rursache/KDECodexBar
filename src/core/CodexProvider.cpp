#include "CodexProvider.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QCoreApplication>
#include <QTimeZone>
#include <QDebug>

CodexProvider::CodexProvider(QObject *parent)
    : Provider(ProviderID::Codex, parent)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this]() {
        if (m_internalState == State::Finished || m_internalState == State::Idle) {
            return;
        }
        qWarning() << "CodexProvider: Timed out waiting for app-server response";
        m_internalState = State::Finished;
        if (m_process) {
            m_process->kill();
            m_process->deleteLater();
            m_process = nullptr;
        }
        setState(ProviderState::Error);
    });
}

CodexProvider::~CodexProvider()
{
    m_timeout.stop();
    if (m_process) {
        m_process->kill();
        m_process->deleteLater();
    }
}

void CodexProvider::refresh()
{
    if (m_internalState != State::Idle && m_internalState != State::Finished) {
        // Already running
        return;
    }

    const QString program = Provider::findCliExecutable("codex");
    if (program.isEmpty()) {
        qWarning() << "CodexProvider: codex executable not found";
        setState(ProviderState::Error);
        return;
    }

    if (m_process) {
        m_process->disconnect(this);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->kill();
        }
        m_process->deleteLater();
        m_process = nullptr;
    }

    m_buffer.clear();
    m_process = new QProcess(this);
    connect(m_process, &QProcess::started, this, &CodexProvider::onProcessStarted);
    connect(m_process, &QProcess::readyReadStandardOutput, this, &CodexProvider::onReadyReadStandardOutput);
    connect(m_process, &QProcess::finished, this, &CodexProvider::onProcessFinished);
    connect(m_process, &QProcess::errorOccurred, this, &CodexProvider::onProcessError);

    m_internalState = State::Starting;
    setState(ProviderState::Active);
    m_timeout.start(15000);

    // Note: recent codex-cli removed "-a untrusted" in favor of "never" / "on-request"
    QStringList arguments;
    arguments << "-s" << "read-only" << "-a" << "never" << "app-server";

    m_process->start(program, arguments);
}

void CodexProvider::onProcessStarted()
{
    m_internalState = State::Initializing;
    
    // Send initialize
    // params: ["clientInfo": ["name": clientName, "version": clientVersion]]    qDebug() << "CodexProvider: Process started, sending initialize";
    
    QJsonObject clientInfo;
    clientInfo["name"] = "codexbar-linux";
    clientInfo["version"] = "2.0.0";
    
    QJsonObject params;
    params["clientInfo"] = clientInfo;
    
    m_initializeId = m_nextId++;
    QJsonObject request;
    request["id"] = m_initializeId;
    request["method"] = "initialize";
    request["params"] = params;
    
    sendPayload(request);
}

void CodexProvider::onReadyReadStandardOutput()
{
    if (!m_process) return;
    m_buffer.append(m_process->readAllStandardOutput());
    
    while (true) {
        int newlineIndex = m_buffer.indexOf('\n');
        if (newlineIndex == -1) break;
        
        QByteArray line = m_buffer.left(newlineIndex);
        m_buffer.remove(0, newlineIndex + 1);
        
        if (line.trimmed().isEmpty()) continue;
        
        QJsonParseError parseError;
        QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
        if (parseError.error == QJsonParseError::NoError && doc.isObject()) {
            handleMessage(doc.object());
        } else {
            qWarning() << "CodexProvider: Failed to parse JSON:" << line;
        }
    }
}

void CodexProvider::handleMessage(const QJsonObject &message)
{
    if (message.contains("id")) {
        int id = message["id"].toInt();
        if (message.contains("result")) {
            handleRpcResult(id, message["result"]);
        } else if (message.contains("error")) {
            QJsonObject err = message["error"].toObject();
            qWarning() << "CodexProvider: RPC Error:" << err["message"].toString();
            // TODO: Handle error state
        }
    } else {
        // Notification or other message
        // macOS ignores notifications usually: if message["id"] == nil ...
    }
}

void CodexProvider::handleRpcResult(int id, const QJsonValue &result)
{
    if (id == m_initializeId) {
        qDebug() << "CodexProvider: Initialized, fetching limits";
        // Initialized. Now send "initialized" notification and then fetch limits.
        sendNotification("initialized");
        
        m_fetchLimitsId = m_nextId++;
        QJsonObject request;
        request["id"] = m_fetchLimitsId;
        request["method"] = "account/rateLimits/read";
        
        sendPayload(request);
        m_internalState = State::FetchingLimits;
        
    } else if (id == m_fetchLimitsId) {
        // Parse rate limits
        // Response structure: { rateLimits: { primary: {...}, secondary: {...}|null, credits: {...} } }
        UsageSnapshot snapshot;
        snapshot.timestamp = QDateTime::currentDateTime();

        QJsonObject root = result.toObject(); // "result" value passed in
        QJsonObject rateLimits = root["rateLimits"].toObject();

        // Helper to parse window
        auto parseWindow = [](const QString &label, const QJsonObject &win) -> UsageLimit {
            UsageLimit limit;
            limit.label = label;
            if (win.isEmpty()) return limit;

            double usedPercent = win["usedPercent"].toDouble();
            limit.used = usedPercent;
            limit.total = 100.0;
            limit.unit = "%";
            if (win.contains("resetsAt") && !win["resetsAt"].isNull()) {
                const qint64 resetsAtSecs = static_cast<qint64>(win["resetsAt"].toDouble());
                if (resetsAtSecs > 0) {
                    const QDateTime resetDt = QDateTime::fromSecsSinceEpoch(resetsAtSecs, QTimeZone::utc());
                    limit.resetDescription = Provider::formatResetDuration(resetDt);
                }
            }
            if (limit.resetDescription.isEmpty()) {
                limit.resetDescription = win["resetDescription"].toString();
            }
            return limit;
        };

        const QJsonObject primary = rateLimits["primary"].toObject();
        const QJsonObject secondary = rateLimits["secondary"].toObject();

        if (!primary.isEmpty()) {
            QString primaryLabel = "Session";
            if (secondary.isEmpty() && primary["windowDurationMins"].toInt() >= 7200) {
                primaryLabel = "Weekly";
            }
            snapshot.limits.append(parseWindow(primaryLabel, primary));
        }
        if (!secondary.isEmpty()) {
            snapshot.limits.append(parseWindow("Weekly", secondary));
        }

        qDebug() << "CodexProvider: Fetched limits. Count:" << snapshot.limits.size();

        m_timeout.stop();
        setSnapshot(snapshot);
        setState(ProviderState::Active);

        m_internalState = State::Finished;

        // Done for this refresh cycle
        m_process->terminate();
    }
}

void CodexProvider::sendPayload(const QJsonObject &payload)
{
    if (!m_process) return;
    QJsonDocument doc(payload);
    QByteArray data = doc.toJson(QJsonDocument::Compact);
    m_process->write(data);
    m_process->write("\n");
}

void CodexProvider::sendNotification(const QString &method, const QJsonObject &params)
{
    QJsonObject p;
    p["method"] = method;
    if (!params.isEmpty()) {
        p["params"] = params;
    }
    sendPayload(p);
}

void CodexProvider::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    m_timeout.stop();
    // If we already finished logically (e.g. successful fetch), ignore the exit status of the killed process
    if (m_internalState == State::Finished) return;

    m_internalState = State::Finished;
    const QByteArray errOut = m_process ? m_process->readAllStandardError().trimmed() : QByteArray();
    if (exitStatus == QProcess::CrashExit) {
        qWarning() << "CodexProvider: Process crashed" << errOut;
        setState(ProviderState::Error);
    } else if (exitCode != 0) {
        qWarning() << "CodexProvider: Process exited with code" << exitCode << errOut;
        setState(ProviderState::Error);
    }
}

void CodexProvider::onProcessError(QProcess::ProcessError error)
{
    m_timeout.stop();
    // If we're done, ignore errors (like Crashed due to terminate())
    if (m_internalState == State::Finished) return;

    qWarning() << "CodexProvider: Process error" << error;
    setState(ProviderState::Error);
    m_internalState = State::Idle;
}
