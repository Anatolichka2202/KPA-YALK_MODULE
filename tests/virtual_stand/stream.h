#pragma once

#include "orbita_stand/sample_source.h"

namespace virtual_stand {
std::unique_ptr<orbita::stand::ISampleSource> createStream();
}
