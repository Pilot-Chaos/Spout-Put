#pragma once

#include <QString>
#include <QWidget>

class QHBoxLayout;
class QToolButton;

namespace versus::ui {

// One persisted expandable section: a checkable header and a content widget whose
// visibility follows it. Open/closed state lives in ui/sections/<id>Open.
class CollapsibleSection : public QWidget {
    Q_OBJECT

  public:
    explicit CollapsibleSection(const QString &id, const QString &title, QWidget *content,
                                bool defaultOpen, QWidget *parent = nullptr);

    QWidget *contentWidget() const;
    bool isOpen() const;
    void setOpen(bool open);
    // Optional widget placed right-aligned on the same header row as the expand/collapse toggle.
    void setHeaderAccessoryWidget(QWidget *widget);

  signals:
    void expandedChanged(bool open);

  private:
    void applyOpen(bool open, bool persist);

    QString id_;
    QString title_;
    QHBoxLayout *headerLayout_ = nullptr;
    QToolButton *toggle_ = nullptr;
    QWidget *content_ = nullptr;
    QWidget *accessory_ = nullptr;
};

}  // namespace versus::ui
