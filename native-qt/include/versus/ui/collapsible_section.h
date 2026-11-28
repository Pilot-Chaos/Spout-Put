#pragma once

#include <QString>
#include <QWidget>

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

  signals:
    void expandedChanged(bool open);

  private:
    void applyOpen(bool open, bool persist);

    QString id_;
    QString title_;
    QToolButton *toggle_ = nullptr;
    QWidget *content_ = nullptr;
};

}  // namespace versus::ui
