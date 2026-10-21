#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QSettings>
#include <QString>

#include <optional>

namespace versus::ui::presets {

inline constexpr int kDefaultConnectionSlots = 6;
inline constexpr int kSlotGrowth = 6;
inline constexpr int kMaxConnectionSlots = 24;
inline constexpr int kQualitySlots = 3;       // default quality slots
inline constexpr int kQualitySlotGrowth = 3;
inline constexpr int kMaxQualitySlots = 9;

enum class StoreKind { Connection, Quality };

enum class QualitySource { FromPreset, Override, Custom };

struct QualitySettings {
    QString resolution = QStringLiteral("1920x1080");
    int fps = 30;
    int bitratePresetKbps = 6000;
    int customBitrateKbps = 4000;
    QString encoderMode = QStringLiteral("auto");

    bool operator==(const QualitySettings &other) const
    {
        return resolution == other.resolution && fps == other.fps &&
               bitratePresetKbps == other.bitratePresetKbps &&
               customBitrateKbps == other.customBitrateKbps &&
               encoderMode == other.encoderMode;
    }
};

struct IdentitySettings {
    QString stream;
    QString room;
    QString password;
    QString label;
    QString audioSource = QStringLiteral("selected-window");
    bool includeMicrophone = false;
    QString microphoneDeviceId;

    bool operator==(const IdentitySettings &other) const
    {
        return stream == other.stream && room == other.room && password == other.password &&
               label == other.label && audioSource == other.audioSource &&
               includeMicrophone == other.includeMicrophone &&
               microphoneDeviceId == other.microphoneDeviceId;
    }
};

struct ConnectionPreset {
    QString name;
    IdentitySettings identity;
    QualitySettings quality;
};

struct QualityPreset {
    QString name;
    QualitySettings quality;
};

struct ChipState {
    QString connectionName;
    QString qualityName;
    bool identityDirty = false;
    bool qualityDirty = false;
};

// Same factory the window uses, so presets and UI settings live in one INI.
QSettings uiSettings();

// Windows DPAPI. Empty result means "not protected" (non-Windows or a failure), and
// callers then store/parse the value without the protection layer.
QByteArray protectBytes(const QByteArray &input, bool decrypt);

QString slotKey(StoreKind kind, int slot);
int slotCount(QSettings &settings, StoreKind kind);
void setSlotCount(QSettings &settings, StoreKind kind, int count);
bool growSlots(QSettings &settings, StoreKind kind);

std::optional<ConnectionPreset> loadConnection(QSettings &settings, int slot);
bool saveConnection(QSettings &settings, int slot, const ConnectionPreset &preset);
std::optional<QualityPreset> loadQuality(QSettings &settings, int slot);
bool saveQuality(QSettings &settings, int slot, const QualityPreset &preset);
void clearSlot(QSettings &settings, StoreKind kind, int slot);

QString maskedPassword(const QString &password);
QJsonObject connectionToJson(const ConnectionPreset &preset);
std::optional<ConnectionPreset> connectionFromJson(const QJsonObject &json);

bool identityEquals(const IdentitySettings &a, const IdentitySettings &b);
bool qualityEquals(const QualitySettings &a, const QualitySettings &b);

ChipState chipState(const std::optional<ConnectionPreset> &active, int overrideSlot,
                    const IdentitySettings &currentIdentity,
                    const QualitySettings &currentQuality,
                    const std::optional<QualitySettings> &overrideValues,
                    const QString &overrideName);

QString qualityChipText(const ChipState &state, int overrideSlot);
QString presetSummary(const ConnectionPreset &preset);
QString saveDialogSummary(const ConnectionPreset &preset);
QString goingLiveText(const ChipState &state, const QString &roomOrStream);

}  // namespace versus::ui::presets
