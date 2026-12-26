#pragma once

#include <cstdint>

struct MEDIA_CUSTOM_CONTENT_INFO_T { int64_t ptsToDecode; };
enum { MEDIA_CUSTOM_SRC_TYPE_ES };

namespace mediapipeline {
struct CustomPipeline {
    void loadSpi_getInfo(MEDIA_CUSTOM_CONTENT_INFO_T *) {}
    void setContentInfo(int, MEDIA_CUSTOM_CONTENT_INFO_T *) {}
    void sendSegmentEvent() {}
};
}
