#include "stream.h"
#include "wire.h"
#include "orbita.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace virtual_stand {
namespace {
constexpr unsigned wordsPerGroup = 2048;
constexpr unsigned groupsPerFrame = 128;

struct Channel {
    const char* address;
    unsigned shift;
    unsigned mask;
};

const Channel channels[] = {
    {"M16P1A10B20T01", 1, 1023}, {"M16P1A10B30T01", 1, 1023},
    {"M16P1A10B40T01", 1, 1023}, {"M16P1A10B50T01", 1, 1023},
    {"M16P1A10B60C11T01", 1, 1023}, {"M16P1A10B60C21T01", 1, 1023},
    {"M16P1A10B60C31T01", 1, 1023}, {"M16P1A30B31T05", 3, 1},
    {"M16P1A30B40C11T05", 7, 1}, {"M16P1A30B40C11T05", 3, 1},
    {"M16P1A30B40C11T05", 4, 1}, {"M16P1A30B40C11T05", 5, 1},
    {"M16P1A30B40C11T05", 6, 1}, {"M16P1A30B40C21T05", 4, 1},
    {"M16P1A30B40C21T05", 3, 1},
};

std::vector<int16_t> encodeGroup(unsigned ordinal, const QList<QByteArray>& codes)
{
    std::vector<unsigned> words(wordsPerGroup);
    for (unsigned i = 1; i < words.size(); i += 2)
        words[i] = (((i / 2) & 255) << 3) | 4;
    for (std::size_t i = 0; i < std::size(channels); ++i) {
        const auto& channel = channels[i];
        const auto layout = orbita::m16GroupChannel(channel.address);
        bool valid = false;
        const unsigned code = codes[qsizetype(i)].toUInt(&valid);
        if (!valid || !layout || code > channel.mask)
            throw std::runtime_error(std::string("Invalid station model channel: ") + channel.address);
        for (auto slot = layout->firstWord; slot < words.size(); slot += layout->stride) {
            words[slot] &= ~(channel.mask << channel.shift);
            words[slot] |= code << channel.shift;
        }
    }
    constexpr unsigned first[] = {0, 1, 1, 1, 1, 0, 0, 0};
    constexpr unsigned second[] = {0, 1, 0, 0, 1, 1, 0, 1};
    const unsigned groupMarker = ordinal % 32 == 31 ? 141 : 114;
    std::vector<int16_t> samples;
    samples.reserve(78125);
    unsigned bitCount = 0;
    unsigned runLength = 0;
    bool previous = false;
    const auto flush = [&] {
        const auto samplesForRun = std::llround(runLength * (10.0 / 3.145728));
        samples.insert(samples.end(), static_cast<std::size_t>(samplesForRun), previous ? 1000 : -1000);
    };
    for (unsigned index = 0; index < words.size(); ++index) {
        const unsigned phrase = index / 16;
        const unsigned word = index % 16;
        const unsigned pair = phrase / 2;
        unsigned marker = 0;
        if (word % 2 == 0) {
            marker = phrase % 2 == 0 ? first[word / 2] : second[word / 2];
            if (phrase % 2 && word == 0)
                marker = (pair >= 56 ? (groupMarker >> (63 - pair)) & 1 : 0)
                    | (pair == 7 && ordinal == 0 ? 1 : 0);
        }
        const unsigned wire = (marker << 11) | (words[index] & 0x7ff);
        for (int bit = 11; bit >= 0; --bit) {
            const bool value = (wire >> bit) & 1;
            if (bitCount && value != previous) {
                flush();
                runLength = 0;
            }
            ++bitCount;
            ++runLength;
            previous = value;
        }
    }
    flush();
    return samples;
}

class Stream final : public orbita::stand::ISampleSource {
public:
    ~Stream() override { close(); }
    bool open() override { return opened_ = exchange("STREAM OPEN") == "OK"; }
    void close() noexcept override {
        stop();
        if (opened_) {
            try { exchange("STREAM CLOSE", 400); } catch (...) {}
        }
        opened_ = false;
    }
    bool isOpen() const noexcept override { return opened_; }
    bool isRunning() const noexcept override { return running_; }
    bool start() override {
        if (!opened_ || running_) return false;
        if (thread_.joinable()) thread_.join();
        delivered_ = 0;
        running_ = true;
        thread_ = std::thread([this] { produce(); });
        return true;
    }
    void stop() noexcept override {
        running_ = false;
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    std::optional<std::uint64_t> freshSampleFence() const noexcept override {
        return running_ ? std::optional<std::uint64_t>{delivered_.load()} : std::nullopt;
    }
    void setSamplesCallback(SamplesCallback callback) override { samples_ = std::move(callback); }
    void setErrorCallback(ErrorCallback callback) override { error_ = std::move(callback); }

private:
    void produce() noexcept {
        try {
            auto deadline = std::chrono::steady_clock::now();
            QList<QByteArray> codes;
            for (unsigned ordinal = 0; running_; ordinal = (ordinal + 1) % groupsPerFrame) {
                if (ordinal % 4 == 0) {
                    codes = exchange("STREAM INPUTS", 500).split(' ');
                    if (codes.size() != std::size(channels))
                        throw std::runtime_error("Virtual ADC stream disconnected");
                }
                auto group = encodeGroup(ordinal, codes);
                delivered_ += group.size();
                if (samples_) samples_(std::move(group));
                deadline += std::chrono::microseconds(7813);
                std::unique_lock<std::mutex> lock(wait_);
                wake_.wait_until(lock, deadline, [this] { return !running_; });
            }
        } catch (const std::exception& ex) {
            running_ = false;
            if (error_) { try { error_(ex.what()); } catch (...) {} }
        }
    }

    bool opened_ = false;
    std::atomic_bool running_{false};
    std::atomic<std::uint64_t> delivered_{0};
    std::thread thread_;
    std::mutex wait_;
    std::condition_variable wake_;
    SamplesCallback samples_;
    ErrorCallback error_;
};
}

std::unique_ptr<orbita::stand::ISampleSource> createStream()
{
    return std::make_unique<Stream>();
}
}
