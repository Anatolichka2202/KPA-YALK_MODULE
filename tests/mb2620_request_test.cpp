#include "tu/hardware/mb2620_controller.h"

#include <cstdlib>
#include <iostream>

using tu::hardware::Mb2620Controller;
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
    Mb2620MessageRequest request;
    request.remoteTerminal = 1;
    request.subaddress = 3;
    request.dataWords = {0x0001, 0x1234, 0xABCD};
    request.messageGapUs = 200;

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
    request.messageGapUs = 199;
    require(!Mb2620Controller::isValidRequest(request), "USB message gap below 200 us must be rejected");

    request.messageGapUs = 65536;
    require(!Mb2620Controller::isValidRequest(request), "message gap outside RTL2 word range must be rejected");

    request.messageGapUs = 200;
    request.dataWords.clear();
    for (int i = 0; i < 32; ++i) request.dataWords.push_back(static_cast<quint16>(i));
    require(Mb2620Controller::isValidRequest(request), "32-word payload must be accepted");

    request.dataWords.push_back(33);
    require(!Mb2620Controller::isValidRequest(request), "payload over 32 words must be rejected");

    return 0;
}
