#pragma once

#include <cstdint>
#include <string>

namespace recording {

// Metadata emitted after a completed event recording and consumed by optional
// persistence or upload sinks. It deliberately contains no local database id.
struct RecordingMetadata {
    std::string file_path;
    std::string event_types;
    int camera_id = -1;
    int64_t start_real_ms = 0;
    int64_t end_real_ms = 0;
    int64_t trigger_real_ms = 0;
    uint64_t file_size_bytes = 0;
    bool complete = false;
};

}  // namespace recording
