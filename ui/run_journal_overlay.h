#pragma once

#include "model/run_types.h"

#include <QPlainTextEdit>

class RunJournalOverlay final : public QPlainTextEdit
{
public:
    explicit RunJournalOverlay(QWidget* host);

    void beginRun();
    void finishRun();
    void appendRunEvent(const tu::RunEvent& event);

};
