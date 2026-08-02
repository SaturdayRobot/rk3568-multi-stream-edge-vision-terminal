#pragma once

#include <cstdint>
#include <set>
#include <string>

namespace recording {

template <typename EventType>
struct RecorderLifecycleState {
    bool recording = false;
    bool start_requested = false;
    int64_t trigger_mono_ns = 0;
    int64_t deadline_mono_ns = 0;
    int64_t clip_limit_mono_ns = 0;
    int64_t trigger_real_ms = 0;
    int64_t clip_start_real_ms = 0;
    int trigger_camera_id = -1;
    std::set<EventType> event_types;
    std::string final_path;

    void reset() {
        recording = false;
        start_requested = false;
        trigger_mono_ns = 0;
        deadline_mono_ns = 0;
        clip_limit_mono_ns = 0;
        trigger_real_ms = 0;
        clip_start_real_ms = 0;
        trigger_camera_id = -1;
        event_types.clear();
        final_path.clear();
    }

    bool idle() const {
        return !recording && !start_requested &&
               trigger_mono_ns == 0 && deadline_mono_ns == 0 &&
               clip_limit_mono_ns == 0 && trigger_real_ms == 0 &&
               clip_start_real_ms == 0 && trigger_camera_id == -1 &&
               event_types.empty() &&
               final_path.empty();
    }
};

}  // namespace recording
