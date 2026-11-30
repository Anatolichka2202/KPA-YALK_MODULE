#include "ui/run_journal_overlay.h"

#include <QDateTime>
#include <QScrollBar>

#include <chrono>

RunJournalOverlay::RunJournalOverlay(QWidget* host)
    : QPlainTextEdit(host)
{
    setObjectName(QStringLiteral("runJournal"));
    setReadOnly(true);
    setLineWrapMode(QPlainTextEdit::WidgetWidth);
    setMaximumBlockCount(400);
    setFixedHeight(108);
    setFrameShape(QFrame::StyledPanel);
    setPlaceholderText(QStringLiteral("Журнал стенда"));
    setStyleSheet(QStringLiteral(
        "QPlainTextEdit#runJournal{"
        "background:rgba(12,18,25,235);color:#d7e1ea;"
        "border:1px solid #42505d;border-radius:5px;"
        "font-family:'Cascadia Mono','Consolas',monospace;font-size:11px;"
        "padding:5px;}"
        "QScrollBar:vertical{background:#0a1722;width:9px;margin:0;}"
        "QScrollBar::handle:vertical{background:#35546a;border-radius:4px;min-height:20px;}"
        "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"
        "QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical{background:transparent;}"));
    hide();
}

void RunJournalOverlay::beginRun()
{
    clear();
    appendPlainText(QStringLiteral("— Журнал стенда —"));
    show();
}

void RunJournalOverlay::finishRun()
{
    if (!isVisible()) return;
    appendPlainText(QStringLiteral("— Проверка завершена —"));
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}

void RunJournalOverlay::appendRunEvent(const tu::RunEvent& event)
{
    const QString stage = QString::fromStdString(event.stage);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
        event.timestamp.time_since_epoch()).count();
    const QString time = QDateTime::fromMSecsSinceEpoch(millis).toString(QStringLiteral("HH:mm:ss.zzz"));
    const QString node = QString::fromStdString(event.nodeId);
    const QString message = QString::fromStdString(event.message);

    appendPlainText(QStringLiteral("%1  [%2]  %3")
        .arg(time, node.isEmpty() ? stage : node, message));
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}
