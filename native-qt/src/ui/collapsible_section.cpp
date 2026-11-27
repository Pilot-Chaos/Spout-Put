#include "versus/ui/collapsible_section.h"

#include "versus/ui/preset_store.h"

#include <QCheckBox>
#include <QSettings>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace versus::ui {

namespace {
QString capitalized(const QString &id)
{
    if (id.isEmpty()) return id;
    return id.left(1).toUpper() + id.mid(1);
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
    toggle_ = new QCheckBox(title, this);
    toggle_->setObjectName(QStringLiteral("sectionToggle") + suffix);
    // The control is still a checkable label (keyboard, accessibility and the
    // existing test contract), but the indicator is hidden and the arrow is the
    // visible affordance. 18px matches the page headings.
    toggle_->setStyleSheet(QStringLiteral(
        "QCheckBox { font-size: 18px; font-weight: 700; padding: 4px 0; }"
        "QCheckBox::indicator { width: 0px; height: 0px; }"));
    toggle_->setCursor(Qt::PointingHandCursor);
    layout->addWidget(toggle_);

    if (content_) {
        content_->setParent(this);
        content_->setObjectName(QStringLiteral("sectionContent") + suffix);
        layout->addWidget(content_);
    }

    QSettings settings = presets::uiSettings();
    const bool open =
        settings.value(QStringLiteral("ui/sections/%1Open").arg(id_), defaultOpen).toBool();
    applyOpen(open, false);

    connect(toggle_, &QCheckBox::toggled, this,
            [this](bool checked) { applyOpen(checked, true); });
}

void CollapsibleSection::applyOpen(bool open, bool persist)
{
    QSignalBlocker blocker(toggle_);
    toggle_->setChecked(open);
    toggle_->setText((open ? QStringLiteral("\u25BC") : QStringLiteral("\u25B6")) +
                     QStringLiteral("  ") + title_);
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

}  // namespace versus::ui
