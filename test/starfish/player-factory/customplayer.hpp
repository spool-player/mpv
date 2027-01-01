#pragma once

#include "custompipeline.hpp"
#include <memory>

namespace mediapipeline {
struct CustomPlayer {
    std::shared_ptr<CustomPipeline> getPipeline() { return {}; }
};
}
