#include "tu/hardware/mb2620_controller.h"
#include "tu/hardware/mb2620_profile.h"

#include <cstdlib>
#include <iostream>

#ifdef BRP_WITH_RTL2
#include "hardware/rtl2_bridge/rtl2_abi.h"
#endif

using tu::hardware::Mb2620Controller;
using tu::hardware::Mb2620MessageProfile;
using tu::hardware::Mb2620MessageRequest;

namespace {
void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}
}

int main()
{
#ifdef BRP_WITH_RTL2
    require(brp_rtl2_abi_v1() == tu::hardware::rtl2Layout(), "GCC/MSVC RTL2 ABI mismatch");
    // Формируем структуру в памяти через DLL. Контроллер и шина в тесте не используются.
    msp_Message message{};
    msp_WORD sampleWords[] = {0x1234, 0xABCD};
    require(msp_BCtoRT(&message, 1, 3, 2, sampleWords, msp_BCCW_CHANNEL_A) != nullptr
            && message.dataWordCount == 2 && message.Data[0] == sampleWords[0]
            && message.Data[1] == sampleWords[1], "RTL2 DLL did not populate the caller's message");
    std::cout << "RTL2 DLL ABI and in-memory message verified\n";
#endif
    Mb2620MessageRequest request;
    request.remoteTerminal = 1;
    request.subaddress = 3;
    request.dataWords = {0x0001, 0x1234, 0xABCD};

    require(Mb2620Controller::isValidRequest(request), "valid BC->RT request rejected");

    QString reason;
    request.remoteTerminal = 31;
    require(!Mb2620Controller::isValidRequest(request, &reason) && !reason.isEmpty(),
            "broadcast RT address must not be accepted by unicast request");

    request.remoteTerminal = 1;
    request.subaddress = 0;
    require(!Mb2620Controller::isValidRequest(request), "mode-code subaddress must not be accepted");

    request.subaddress = 3;
    request.dataWords.clear();
    require(!Mb2620Controller::isValidRequest(request), "empty data payload must not be accepted");

    request.dataWords = {0x0001};
    require(Mb2620Controller::isValidRequest(request), "one-word payload must be accepted");

    request.dataWords.clear();
    for (int i = 0; i < 32; ++i) request.dataWords.push_back(static_cast<quint16>(i));
    require(Mb2620Controller::isValidRequest(request), "32-word payload must be accepted");

    request.dataWords.push_back(33);
    require(!Mb2620Controller::isValidRequest(request), "payload over 32 words must be rejected");

    Mb2620MessageProfile profile;
    profile.name = QStringLiteral("Тестовый профиль формата");
    profile.request.remoteTerminal = 2;
    profile.request.subaddress = 4;
    profile.request.channelA = true;
    profile.request.dataWords = {0x0000, 0x1234, 0xABCD};

    QByteArray encoded;
    require(profile.toJson(&encoded, &reason), "valid profile serialization failed");
    Mb2620MessageProfile decoded;
    require(Mb2620MessageProfile::fromJson(encoded, &decoded, &reason),
            "serialized profile did not parse");
    require(decoded.name == profile.name, "profile name did not round-trip");
    require(decoded.request.remoteTerminal == 2, "RT address did not round-trip");
    require(decoded.request.subaddress == 4, "subaddress did not round-trip");
    require(decoded.request.channelA, "channel did not round-trip");
    require(decoded.request.dataWords == profile.request.dataWords,
            "DATA words did not round-trip");

    const QByteArray invalidEmptyName = R"({"schemaVersion":1,"name":" ","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":1,"subaddress":1,"channel":"A","dataWords":["0000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidEmptyName, &decoded, &reason),
            "empty profile name must be rejected");

    const QByteArray invalidVersion = R"({"schemaVersion":2,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":1,"subaddress":1,"channel":"A","dataWords":["0000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidVersion, &decoded, &reason),
            "unknown profile schema version must be rejected");

    const QByteArray invalidChannel = R"({"schemaVersion":1,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":1,"subaddress":1,"channel":"C","dataWords":["0000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidChannel, &decoded, &reason),
            "unknown bus channel must be rejected");

    const QByteArray invalidWord = R"({"schemaVersion":1,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":1,"subaddress":1,"channel":"A","dataWords":["10000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidWord, &decoded, &reason),
            "DATA word wider than 16 bits must be rejected");

    const QByteArray invalidBroadcast = R"({"schemaVersion":1,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":31,"subaddress":1,"channel":"A","dataWords":["0000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidBroadcast, &decoded, &reason),
            "broadcast RT address must be rejected by unicast profile");

    const QByteArray invalidRepeat = R"({"schemaVersion":1,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"periodic","rtAddress":1,"subaddress":1,"channel":"A","dataWords":["0000"]})";
    require(!Mb2620MessageProfile::fromJson(invalidRepeat, &decoded, &reason),
            "periodic profiles must not be accepted by one-shot implementation");

    const QByteArray unexpectedSchedule = R"({"schemaVersion":1,"name":"x","transport":"MIL-STD-1553B","direction":"BC_TO_RT","mode":"one_shot","rtAddress":1,"subaddress":1,"channel":"A","dataWords":["0000"],"periodUs":1000})";
    require(!Mb2620MessageProfile::fromJson(unexpectedSchedule, &decoded, &reason),
            "unrecognized schedule fields must not be silently ignored");

    return 0;
}
