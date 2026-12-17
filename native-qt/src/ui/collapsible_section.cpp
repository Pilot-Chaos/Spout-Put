#include "versus/ui/collapsible_section.h"

#include "versus/ui/preset_store.h"

#include <QHBoxLayout>
#include <QIcon>
#include <QPainter>
#include <QPixmap>
#include <QPoint>
#include <QPolygon>
#include <QSettings>
#include <QSignalBlocker>
#include <QToolButton>
#include <QVBoxLayout>

namespace versus::ui {

namespace {
QString capitalized(const QString &id)
{
    if (id.isEmpty()) return id;
    return id.left(1).toUpper() + id.mid(1);
}

// Both states share one 18px canvas and the same triangle area, rotated. The
// same colour is painted explicitly because the app theme is a stylesheet, not a
// palette, and a style-drawn arrow would take the default dark palette colour.
QIcon arrowIcon(bool open)
{
    QPixmap pixmap(18, 18);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(QStringLiteral("#eaf4ff")));
    QPolygon triangle;
    if (open) {
        triangle << QPoint(4, 6) << QPoint(14, 6) << QPoint(9, 14);
    } else {
        triangle << QPoint(6, 4) << QPoint(6, 14) << QPoint(14, 9);
    }
    painter.drawPolygon(triangle);
    painter.end();
    return QIcon(pixmap);
}
}  // namespace

CollapsibleSection::CollapsibleSection(const QString &id, const QString &title, QWidget *content,
                                       bool defaultOpen, QWidget *parent)
    : QWidget(parent), id_(id), title_(title), content_(content)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    const QString suffix = capitalized(id);
    toggle_ = new QToolButton(this);
    toggle_->setObjectName(QStringLiteral("sectionToggle") + suffix);
    toggle_->setText(title);
    toggle_->setCheckable(true);
    toggle_->setAutoRaise(true);
    toggle_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    // One fixed-size painted arrow for both states: character glyphs
    // (U+25B6/U+25BC) render at different widths and made the header jump.
    toggle_->setIconSize(QSize(18, 18));
    toggle_->setIcon(arrowIcon(false));
    toggle_->setAccessibleName(title);
    toggle_->setAccessibleDescription(QStringLiteral("Expand or collapse this section"));
    toggle_->setCursor(Qt::PointingHandCursor);
    toggle_->setStyleSheet(QStringLiteral(
        "QToolButton { font-size: 18px; font-weight: 700; padding: 4px 0; border: none; "
        "background: transparent; }"));
    headerLayout_ = new QHBoxLayout();
    headerLayout_->setContentsMargins(0, 0, 0, 0);
    headerLayout_->setSpacing(8);
    headerLayout_->addWidget(toggle_);
    headerLayout_->addStretch(1);
    layout->addLayout(headerLayout_);

    if (content_) {
        content_->setParent(this);
        content_->setObjectName(QStringLiteral("sectionContent") + suffix);
        layout->addWidget(content_);
    }

    QSettings settings = presets::uiSettings();
    const bool open =
        settings.value(QStringLiteral("ui/sections/%1Open").arg(id_), defaultOpen).toBool();
    applyOpen(open, false);

    connect(toggle_, &QToolButton::toggled, this,
            [this](bool checked) { applyOpen(checked, true); });
}

void CollapsibleSection::applyOpen(bool open, bool persist)
{
    QSignalBlocker blocker(toggle_);
    toggle_->setChecked(open);
    toggle_->setIcon(arrowIcon(open));
    if (content_) content_->setVisible(open);
    if (persist) {
        QSettings settings = presets::uiSettings();
        settings.setValue(QStringLiteral("ui/sections/%1Open").arg(id_), open);
        settings.sync();
    }
    emit expandedChanged(open);
}

QWidget *CollapsibleSection::contentWidget() const
{
    return content_;
}

bool CollapsibleSection::isOpen() const
{
    return toggle_ != nullptr && toggle_->isChecked();
}

void CollapsibleSection::setOpen(bool open)
{
    applyOpen(open, true);
}

void CollapsibleSection::setHeaderAccessoryWidget(QWidget *widget)
{
    if (accessory_ != nullptr && headerLayout_ != nullptr) {
        headerLayout_->removeWidget(accessory_);
        accessory_->setParent(nullptr);
    }
    accessory_ = widget;
    if (accessory_ != nullptr && headerLayout_ != nullptr) {
        accessory_->setParent(this);
        headerLayout_->addWidget(accessory_);
    }
}

}  // namespace versus::ui
