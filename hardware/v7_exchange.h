#pragma once

namespace tu::hardware {

// При исключении состояние остаётся dirty. Следующий запрос разрешён
// только после успешного device clear; повтор не может читать старый ответ.
template<class Clear, class Read>
double readV7Exchange(bool& dirty, Clear clear, Read read)
{
    if (dirty) clear();
    dirty = true;
    const auto value = read();
    dirty = false;
    return value;
}

inline bool canRetryV7Point(bool v7Failed, bool cleanupPending, bool alreadyRetried,
                            bool cancelled, bool captureHealthy) noexcept
{
    return v7Failed && !cleanupPending && !alreadyRetried && !cancelled && captureHealthy;
}

} // namespace tu::hardware
