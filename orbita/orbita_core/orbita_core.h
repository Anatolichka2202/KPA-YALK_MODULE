#pragma once

#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <string>
#include <vector>
#include <queue>
#include <optional>

#include "../include/orbita.h"           // ChannelSpec, Snapshot, Stats, DataCallback
#include "../decoder/frame_decoder_m16.h"
#include "../decoder/frame_decoder_m8.h"
#include "../decoder/bitstream_recover.h"
#include "../decoder/fifo_buffer.h"
#include "channel_registry.h"
#include "group_sample_origin.h"

namespace orbita {

class Context {
public:
    Context(Informativity format, double samplesPerSecond);
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Context(Context&&) = delete;

    // Единственный вход raw samples. Владение физическим sample source находится
    // выше, на уровне Station/integration.
    void pushSamples(std::vector<int16_t> samples) { pushToQueue(std::move(samples)); }
    CaptureDiagnostics captureDiagnostics() const {
        return {peak_queued_samples_.load(std::memory_order_relaxed),
                max_group_callback_us_.load(std::memory_order_relaxed)};
    }

    // Каналы (горячая замена)
    void setChannels(const std::vector<ChannelSpec>& specs);
    std::vector<ChannelSpec> getChannels() const;

    // Жизненный цикл декодера
    void start();
    void stop();
    void stopDiscardPending();
    void pause();
    void resume();
    bool isRunning() const { return is_running_.load(); }
    bool isPaused()  const { return paused_.load(); }
    void setInvertSignal(bool invert);

    // Запись TLM
    void startRecording(const std::string& filename);
    void stopRecording();
    bool isRecording() const;

    // Данные
    bool waitForData(std::chrono::milliseconds timeout);
    Snapshot getSnapshot() const;
    std::optional<double> getValueByAddress(const std::string& address) const;
    Stats getStats() const;
    uint32_t getCurrentTimeSeconds() const;
    std::optional<uint32_t> getBoardTimeSeconds() const;
    bool isBoardTimeFresh(std::chrono::milliseconds maxAge) const;
    void setDataCallback(DataCallback cb);
    void setGroupCallback(GroupCallback cb);
    void setGroupOriginCallback(GroupOriginCallback cb);

private:
    std::unique_ptr<FrameDecoder> decoder_;
    FrameDecoderM8* m8Decoder_ = nullptr;
    // Доступ к записи и декодеру синхронизируется с рабочим потоком.
    mutable std::recursive_mutex decoder_mutex_;

    // Битовый конвейер
    FifoBuffer          bitFifo_;
    BitstreamRecoverer  recoverer_;
    GroupSampleOrigin groupOrigin_;
    uint64_t rawSampleOffset_ = 0;

    // Реестр каналов (RCU snapshot)
    ChannelRegistry     registry_;

    // Живые значения, выровнены по entries текущего снапшота реестра
    mutable std::mutex   values_mutex_;
    std::vector<double>  values_;
    std::vector<uint8_t> valid_;
    std::vector<std::chrono::steady_clock::time_point> updatedAt_;

    // Параметры
    std::atomic<bool> invert_signal_{false};
    const int informativnost_;
    std::atomic<bool> is_running_{false};
    std::atomic<bool> paused_{false};

    // Декодерный поток
    std::thread       decoder_thread_;
    std::atomic<bool> stop_worker_{false};

    // Очередь отсчётов: внешний station sample source → декодерный поток
    std::queue<std::vector<int16_t>> sample_queue_;
    std::mutex               queue_mutex_;
    std::condition_variable  queue_cv_;
    std::condition_variable  processed_cv_;
    uint64_t queued_count_ = 0;
    std::size_t queued_samples_ = 0;
    std::atomic<std::size_t> peak_queued_samples_{0};
    std::atomic<uint64_t> max_group_callback_us_{0};
    uint64_t processed_count_ = 0;

    // Сигнализация «данные готовы»
    mutable std::mutex       data_mutex_;
    std::condition_variable  data_cv_;
    std::atomic<bool>        data_updated_{false};

    // Бортовое время (МТВ), извлекается из маркера кадра независимо от каналов
    static constexpr uint32_t noBoardTime = 0xFFFFFFFF;
    std::atomic<uint32_t>    current_mtv_{noBoardTime};
    std::atomic<std::chrono::steady_clock::duration::rep> mtv_received_ticks_{0};

    // Статистика
    std::atomic<uint64_t> samples_processed_{0};
    std::chrono::steady_clock::time_point start_time_;

    // Push-колбэк
    DataCallback data_callback_;
    GroupCallback group_callback_;
    GroupOriginCallback group_origin_callback_;
    std::mutex   callback_mutex_;

    // Приватные методы
    void pushToQueue(std::vector<int16_t>&& samples);
    void publishDecoderStats();
    mutable std::mutex decoderStatsMutex_;
    Stats decoderStats_{};
    void decoderLoop();
    void onDecoderGroup(const std::vector<uint16_t>& group12, int groupNum, int ciklNum);

    // Сборка значений (вызывать под values_mutex_; cfg по размеру совпадает с values_)
    void fillValuesLocked(const ChannelRegistry::Snapshot& cfg, Snapshot& out) const;
};

} // namespace orbita
