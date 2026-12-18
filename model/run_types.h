#pragma once

#include <chrono>
#include <map>
#include <string>
#include <vector>

namespace tu {

enum class RunVerdict {
    NotRun,
    Ok,
    Fail,
    Incomplete,
    Error,
    Aborted,
};

struct MeasurementResult {
    std::string parameterKey;
    std::string title;
    double reference = 0.0;
    double measured = 0.0;
    double lowerLimit = 0.0;
    double upperLimit = 0.0;
    std::string unit;
    RunVerdict verdict = RunVerdict::Error;
    std::string message;
    std::map<std::string, std::string> attributes;
};

struct ProcedureResult {
    RunVerdict verdict = RunVerdict::Error;
    std::string message;
    std::vector<MeasurementResult> measurements;
};

struct RunEvent {
    std::chrono::system_clock::time_point timestamp{};
    std::string nodeId;
    std::string stage;
    std::string message;
    RunVerdict verdict = RunVerdict::NotRun;
    std::map<std::string, std::string> data;
};

struct StepRunResult {
    std::string nodeId;
    std::string title;
    std::string tuRequirement;
    RunVerdict verdict = RunVerdict::NotRun;
    std::string message;
    std::vector<MeasurementResult> measurements;
    std::vector<StepRunResult> children;
    bool operatorSkipped = false;
    bool forcedOk = false; // Решение оператора. Фактические вердикты попыток и их измерения сохраняются.
    std::string equipmentGroup; // Раздел списка этапов. Порядок исполнения задаётся порядком шагов.
};

struct ScenarioRunResult {
    std::string runId;
    std::string scenarioId;
    std::string scenarioTitle;
    std::string scenarioVersion;
    std::string objectSerial;
    std::chrono::system_clock::time_point startedAt{};
    std::chrono::system_clock::time_point finishedAt{};
    RunVerdict verdict = RunVerdict::NotRun;
    std::vector<StepRunResult> steps;
    std::vector<RunEvent> events;
    std::map<std::string, std::string> configuration;
    std::string testConditions; // Условия для шапки протокола, без влияния на критерии.
};

inline bool usedWorkingTolerance(const StepRunResult& step)
{
    for (const auto& value : step.measurements) {
        const auto band = value.attributes.find("tolerance_band");
        if (band != value.attributes.end() && band->second == "working_only") return true;
    }
    return false;
}

inline bool usedWorkingTolerance(const ScenarioRunResult& run)
{
    for (const auto& step : run.steps)
        if (usedWorkingTolerance(step)) return true;
    return false;
}

const char* toString(RunVerdict verdict) noexcept;
RunVerdict combineVerdicts(RunVerdict current, RunVerdict next) noexcept;

} // namespace tu
