#include "GeminiProvider.h"
#include <QNetworkReply>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QDebug>

// Extracted from Gemini CLI bundle
static const QString kClientId = "681255809395-oo8ft2oprdrnp9e3aqf6av3hmdib135j.apps.googleusercontent.com";
static const QString kClientSecret = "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";
static const QString kLoadCodeAssistEndpoint = "https://cloudcode-pa.googleapis.com/v1internal:loadCodeAssist";
static const QString kQuotaEndpoint = "https://cloudcode-pa.googleapis.com/v1internal:retrieveUserQuota";
static const QString kTokenEndpoint = "https://oauth2.googleapis.com/token";

GeminiProvider::GeminiProvider(QObject *parent)
    : Provider(ProviderID::Gemini, parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

GeminiProvider::~GeminiProvider() = default;

void GeminiProvider::refresh() {
    if (!loadCredentials()) {
        setState(ProviderState::Error);
        return;
    }

    m_projectId.clear();
    m_consumerTierUnsupported = false;

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Refresh if expired or expiring soon (within 5 minutes)
    if (m_creds.expiryDateMs > 0 && now > (m_creds.expiryDateMs - 300000)) {
        refreshAccessToken();
    } else {
        loadCodeAssist();
    }
}

bool GeminiProvider::loadCredentials() {
    QString home = QDir::homePath();
    QFile file(home + "/.gemini/oauth_creds.json");
    if (!file.open(QIODevice::ReadOnly)) {
        qDebug() << "GeminiProvider: Could not open credentials file.";
        return false;
    }

    QByteArray data = file.readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);
    QJsonObject root = doc.object();

    m_creds.accessToken = root.value("access_token").toString();
    m_creds.refreshToken = root.value("refresh_token").toString();
    m_creds.expiryDateMs = static_cast<qint64>(root.value("expiry_date").toDouble());

    return !m_creds.accessToken.isEmpty();
}

void GeminiProvider::saveCredentials(const QJsonObject &json) {
    QString home = QDir::homePath();
    QFile file(home + "/.gemini/oauth_creds.json");
    if (!file.open(QIODevice::ReadOnly)) {
        return; // Handle error?
    }
    
    // Read existing to preserve other fields like id_token if needed
    QByteArray data = file.readAll();
    file.close();
    
    QJsonDocument doc = QJsonDocument::fromJson(data);
    QJsonObject root = doc.object();
    
    // Update fields
    if (json.contains("access_token")) root["access_token"] = json["access_token"];
    if (json.contains("expires_in")) {
        double expiresIn = json["expires_in"].toDouble();
        root["expiry_date"] = static_cast<double>(QDateTime::currentMSecsSinceEpoch() + (expiresIn * 1000));
        m_creds.expiryDateMs = static_cast<qint64>(root["expiry_date"].toDouble());
    }
    
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(root).toJson());
    }
    
    // Update local cache
    if (json.contains("access_token")) m_creds.accessToken = json["access_token"].toString();
}

void GeminiProvider::refreshAccessToken() {
    if (m_isRefreshing) return;
    m_isRefreshing = true;
    
    QUrl url(kTokenEndpoint);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    
    QByteArray body;
    body.append("client_id=" + kClientId.toUtf8());
    body.append("&client_secret=" + kClientSecret.toUtf8());
    body.append("&refresh_token=" + m_creds.refreshToken.toUtf8());
    body.append("&grant_type=refresh_token");
    
    QNetworkReply *reply = m_nam->post(request, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply](){
        onTokenRefreshReply(reply);
    });
}

void GeminiProvider::onTokenRefreshReply(QNetworkReply *reply) {
    m_isRefreshing = false;
    reply->deleteLater();
    
    if (reply->error() != QNetworkReply::NoError) {
        qDebug() << "GeminiProvider: Token refresh failed:" << reply->errorString();
        setState(ProviderState::Error);
        return;
    }
    
    QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    saveCredentials(doc.object());
    
    // Retry fetch via loadCodeAssist -> retrieveUserQuota
    loadCodeAssist();
}

void GeminiProvider::loadCodeAssist() {
    QUrl url(kLoadCodeAssistEndpoint);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", ("Bearer " + m_creds.accessToken).toUtf8());

    QJsonObject meta;
    meta["ideType"] = "IDE_UNSPECIFIED";
    meta["platform"] = "PLATFORM_UNSPECIFIED";
    meta["pluginType"] = "GEMINI";

    QJsonObject body;
    body["metadata"] = meta;

    QNetworkReply *reply = m_nam->post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onLoadCodeAssistReply(reply);
    });
}

void GeminiProvider::onLoadCodeAssistReply(QNetworkReply *reply) {
    reply->deleteLater();

    if (reply->error() == QNetworkReply::NoError) {
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const QJsonValue projectVal = root.value("cloudaicompanionProject");
        if (projectVal.isString() && !projectVal.toString().isEmpty()) {
            m_projectId = projectVal.toString();
        } else if (projectVal.isObject()) {
            m_projectId = projectVal.toObject().value("id").toString();
        }

        const QJsonArray ineligible = root.value("ineligibleTiers").toArray();
        for (const QJsonValue &tierVal : ineligible) {
            if (tierVal.toObject().value("reasonCode").toString() == "UNSUPPORTED_CLIENT") {
                m_consumerTierUnsupported = true;
                break;
            }
        }
    }

    fetchQuota();
}

void GeminiProvider::fetchQuota() {
    QUrl url(kQuotaEndpoint);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", ("Bearer " + m_creds.accessToken).toUtf8());

    QJsonObject payload;
    if (!m_projectId.isEmpty()) {
        payload["project"] = m_projectId;
    }
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    QNetworkReply *reply = m_nam->post(request, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply](){ onQuotaReply(reply); });
}

void GeminiProvider::onQuotaReply(QNetworkReply *reply) {
    reply->deleteLater();

    if (reply->error() != QNetworkReply::NoError) {
        const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (statusCode == 403 && m_consumerTierUnsupported) {
            qWarning() << "GeminiProvider: Consumer Gemini CLI OAuth is no longer supported by Google; use the Antigravity provider (agy) instead.";
        } else {
            qDebug() << "GeminiProvider: Quota fetch failed:" << reply->errorString();
        }
        // If 401, force refresh next time
        if (statusCode == 401) {
            m_creds.expiryDateMs = 0;
        }
        setState(ProviderState::Error);
        return;
    }

    QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    QJsonObject root = doc.object();
    QJsonArray buckets = root.value("buckets").toArray();

    UsageSnapshot snap;
    snap.timestamp = QDateTime::currentDateTime();
    snap.limits.clear();

    // Group by model, keeping the lowest fraction (highest usage)
    struct LimitInfo {
        double usedPct;
        QString resetTime;
    };
    QMap<QString, LimitInfo> modelUsage;

    for (const QJsonValue &v : buckets) {
        QJsonObject b = v.toObject();
        QString modelId = b.value("modelId").toString();
        if (modelId.isEmpty() || !b.contains("remainingFraction")) continue;

        double fraction = b.value("remainingFraction").toDouble();
        double used = qBound(0.0, (1.0 - fraction) * 100.0, 100.0);

        // Keep the WORST usage per model (highest used %)
        if (!modelUsage.contains(modelId) || used > modelUsage[modelId].usedPct) {
            modelUsage[modelId] = { used, b.value("resetTime").toString() };
        }
    }

    auto appendSummary = [&](const QString &label, const QString &filterSubstring) -> bool {
        bool matched = false;
        LimitInfo worst = { -1.0, {} };
        for (auto it = modelUsage.cbegin(); it != modelUsage.cend(); ++it) {
            if (it.key().contains(filterSubstring, Qt::CaseInsensitive)) {
                if (!matched || it.value().usedPct > worst.usedPct) {
                    worst = it.value();
                    matched = true;
                }
            }
        }
        if (!matched) return false;

        UsageLimit limit;
        limit.label = label;
        limit.used = worst.usedPct;
        limit.total = 100.0;
        limit.unit = "%";
        limit.resetDescription = Provider::formatResetDuration(
            QDateTime::fromString(worst.resetTime, Qt::ISODate));
        snap.limits.append(limit);
        return true;
    };

    // Prefer Pro first, then Flash (matching any Gemini version such as 2.5 or 3)
    const bool hasPro = appendSummary("Pro", "pro");
    const bool hasFlash = appendSummary("Flash", "flash");

    // Fallback: if API returned other model IDs without "pro"/"flash", still show them
    if (!hasPro && !hasFlash) {
        for (auto it = modelUsage.cbegin(); it != modelUsage.cend(); ++it) {
            UsageLimit limit;
            limit.label = it.key();
            limit.used = it.value().usedPct;
            limit.total = 100.0;
            limit.unit = "%";
            limit.resetDescription = Provider::formatResetDuration(
                QDateTime::fromString(it.value().resetTime, Qt::ISODate));
            snap.limits.append(limit);
        }
    }

    setSnapshot(snap);
    setState(ProviderState::Active);
}
