#pragma once

class BrpRuntimeSession final {
public:
    BrpRuntimeSession();
    ~BrpRuntimeSession();
    BrpRuntimeSession(const BrpRuntimeSession&) = delete;
    BrpRuntimeSession& operator=(const BrpRuntimeSession&) = delete;
    bool ready() const { return ready_; }

private:
    void* directLock_ = nullptr;
    bool ready_ = true;
};
