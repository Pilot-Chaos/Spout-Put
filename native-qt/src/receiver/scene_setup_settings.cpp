#include "versus/receiver/scene_setup_settings.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QString>

#include <algorithm>

#include "versus/ui/preset_store.h"

namespace versus::receiver {

namespace {

constexpr const char *kBackendKey = "sceneSetup/backend";
constexpr const char *kSceneNameKey = "sceneSetup/sceneName";
constexpr const char *kSourcePrefixKey = "sceneSetup/sourcePrefix";
constexpr const char *kSkipConfirmKey = "sceneSetup/skipConfirm";
constexpr const char *kAllowLanKey = "sceneSetup/allowLan";
constexpr const char *kObsAutoConfigKey = "sceneSetup/obsAutoReadConfig";
constexpr const char *kObsHostKey = "sceneSetup/obsHost";
constexpr const char *kObsPortKey = "sceneSetup/obsPort";
constexpr const char *kSlHostKey = "sceneSetup/streamlabsHost";
constexpr const char *kSlPortKey = "sceneSetup/streamlabsPort";
constexpr const char *kCredentialsKey = "sceneSetup/credentials";

QString backendToString(SceneSetupBackend backend)
{
    switch (backend) {
        case SceneSetupBackend::Obs:
            return QStringLiteral("obs");
        case SceneSetupBackend::Streamlabs:
            return QStringLiteral("streamlabs");
        case SceneSetupBackend::None:
            break;
    }
    return QStringLiteral("none");
}

SceneSetupBackend backendFromString(const QString &value)
{
    if (value == QStringLiteral("obs")) return SceneSetupBackend::Obs;
    if (value == QStringLiteral("streamlabs")) return SceneSetupBackend::Streamlabs;
    return SceneSetupBackend::None;
}

}  // namespace

SceneSetupConfig SceneSetupSettings::load() const
{
    SceneSetupConfig cfg;
    QSettings settings = ui::presets::uiSettings();

    cfg.backend = backendFromString(
        settings.value(QString::fromLatin1(kBackendKey), QStringLiteral("none")).toString());
    cfg.sceneName = settings
                        .value(QString::fromLatin1(kSceneNameKey),
                               QStringLiteral("Spout Put Receiver"))
                        .toString()
                        .toStdString();
    cfg.sourcePrefix = settings
                           .value(QString::fromLatin1(kSourcePrefixKey),
                                  QStringLiteral("Spout Put Receiver"))
                           .toString()
                           .toStdString();
    cfg.skipConfirm = settings.value(QString::fromLatin1(kSkipConfirmKey), false).toBool();
    cfg.allowLan = settings.value(QString::fromLatin1(kAllowLanKey), false).toBool();

    cfg.obs.autoReadConfig =
        settings.value(QString::fromLatin1(kObsAutoConfigKey), true).toBool();
    cfg.obs.host = settings
                       .value(QString::fromLatin1(kObsHostKey), QStringLiteral("127.0.0.1"))
                       .toString()
                       .toStdString();
    cfg.obs.port = std::clamp(settings.value(QString::fromLatin1(kObsPortKey), 4455).toInt(), 1,
                              65535);

    cfg.streamlabs.host = settings
                              .value(QString::fromLatin1(kSlHostKey), QStringLiteral("127.0.0.1"))
                              .toString()
                              .toStdString();
    cfg.streamlabs.port =
        std::clamp(settings.value(QString::fromLatin1(kSlPortKey), 59650).toInt(), 1, 65535);

    const QByteArray stored = settings.value(QString::fromLatin1(kCredentialsKey)).toByteArray();
    if (!stored.isEmpty()) {
        const QByteArray jsonBytes = ui::presets::protectBytes(stored, true);
        if (!jsonBytes.isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
            if (doc.isObject()) {
                const QJsonObject obj = doc.object();
                cfg.obs.password = obj.value(QStringLiteral("obsPassword")).toString().toStdString();
                cfg.streamlabs.token =
                    obj.value(QStringLiteral("streamlabsToken")).toString().toStdString();
            }
        }
    }

    return cfg;
}

void SceneSetupSettings::save(const SceneSetupConfig &config) const
{
    QSettings settings = ui::presets::uiSettings();
    settings.setValue(QString::fromLatin1(kBackendKey), backendToString(config.backend));
    settings.setValue(QString::fromLatin1(kSceneNameKey), QString::fromStdString(config.sceneName));
    settings.setValue(QString::fromLatin1(kSourcePrefixKey),
                      QString::fromStdString(config.sourcePrefix));
    settings.setValue(QString::fromLatin1(kSkipConfirmKey), config.skipConfirm);
    settings.setValue(QString::fromLatin1(kAllowLanKey), config.allowLan);

    settings.setValue(QString::fromLatin1(kObsAutoConfigKey), config.obs.autoReadConfig);
    settings.setValue(QString::fromLatin1(kObsHostKey), QString::fromStdString(config.obs.host));
    settings.setValue(QString::fromLatin1(kObsPortKey), std::clamp(config.obs.port, 1, 65535));

    settings.setValue(QString::fromLatin1(kSlHostKey),
                      QString::fromStdString(config.streamlabs.host));
    settings.setValue(QString::fromLatin1(kSlPortKey),
                      std::clamp(config.streamlabs.port, 1, 65535));

    QJsonObject creds;
    creds.insert(QStringLiteral("obsPassword"), QString::fromStdString(config.obs.password));
    creds.insert(QStringLiteral("streamlabsToken"),
                 QString::fromStdString(config.streamlabs.token));
    const QByteArray plain = QJsonDocument(creds).toJson(QJsonDocument::Compact);
    const QByteArray protectedBlob = ui::presets::protectBytes(plain, false);
    if (!protectedBlob.isEmpty()) {
        settings.setValue(QString::fromLatin1(kCredentialsKey), protectedBlob);
    }
    settings.sync();
}

void SceneSetupSettings::clear() const
{
    QSettings settings = ui::presets::uiSettings();
    settings.remove(QString::fromLatin1(kBackendKey));
    settings.remove(QString::fromLatin1(kSceneNameKey));
    settings.remove(QString::fromLatin1(kSourcePrefixKey));
    settings.remove(QString::fromLatin1(kSkipConfirmKey));
    settings.remove(QString::fromLatin1(kAllowLanKey));
    settings.remove(QString::fromLatin1(kObsAutoConfigKey));
    settings.remove(QString::fromLatin1(kObsHostKey));
    settings.remove(QString::fromLatin1(kObsPortKey));
    settings.remove(QString::fromLatin1(kSlHostKey));
    settings.remove(QString::fromLatin1(kSlPortKey));
    settings.remove(QString::fromLatin1(kCredentialsKey));
    settings.sync();
}

}  // namespace versus::receiver
