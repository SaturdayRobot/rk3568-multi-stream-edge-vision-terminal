#include "pipeline/model_registry.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>

namespace pipeline {

struct ModelHandleState {
    mutable std::shared_mutex mutex;
    std::shared_ptr<const ModelRegistryEntry> entry;
};

namespace {

bool validThreshold(float value) {
    return value >= 0.0F && value <= 1.0F;
}

bool validStateTransition(ModelContextState from, ModelContextState to) {
    switch (from) {
        case ModelContextState::Registered:
            return to == ModelContextState::Loading ||
                   to == ModelContextState::Failed ||
                   to == ModelContextState::Retired;
        case ModelContextState::Loading:
            return to == ModelContextState::Ready ||
                   to == ModelContextState::Failed ||
                   to == ModelContextState::Retired;
        case ModelContextState::Ready:
            return to == ModelContextState::Retired;
        case ModelContextState::Failed:
            return to == ModelContextState::Retired;
        case ModelContextState::Retired:
            return false;
    }
    return false;
}

}  // namespace

std::uint32_t ModelHandle::generation() const {
    const auto snapshot = entry();
    return snapshot ? snapshot->generation : 0;
}

std::string ModelHandle::modelId() const {
    const auto snapshot = entry();
    return snapshot ? snapshot->registration.model_id : std::string{};
}

std::shared_ptr<const ModelRegistryEntry> ModelHandle::entry() const {
    if (!state_) return {};
    std::shared_lock<std::shared_mutex> lock(state_->mutex);
    return state_->entry;
}

void ModelRegistry::setError(std::string* error, const char* message) {
    if (error) *error = message;
}

bool ModelRegistry::validateRegistration(
    const ModelRegistration& registration, std::string* error) {
    if (registration.model_id.empty()) {
        setError(error, "model_id is empty");
        return false;
    }
    if (registration.version.empty()) {
        setError(error, "version is empty");
        return false;
    }
    if (registration.path.empty()) {
        setError(error, "model path is empty");
        return false;
    }
    if (registration.class_count <= 0) {
        setError(error, "class_count must be positive");
        return false;
    }
    if (!validThreshold(registration.confidence_threshold)) {
        setError(error, "confidence_threshold must be in [0, 1]");
        return false;
    }
    if (!validThreshold(registration.nms_threshold)) {
        setError(error, "nms_threshold must be in [0, 1]");
        return false;
    }
    return true;
}

std::optional<ModelHandle> ModelRegistry::registerModel(
    const ModelRegistration& registration, std::string* error) {
    if (!validateRegistration(registration, error)) return std::nullopt;

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (entries_by_id_.find(registration.model_id) != entries_by_id_.end()) {
        setError(error, "model_id already exists");
        return std::nullopt;
    }
    if (next_registration_order_ == 0 ||
        next_registration_order_ == std::numeric_limits<std::uint64_t>::max()) {
        setError(error, "model registration order exhausted");
        return std::nullopt;
    }
    const auto generation_found =
        last_generation_by_id_.find(registration.model_id);
    if (generation_found != last_generation_by_id_.end() &&
        generation_found->second ==
            std::numeric_limits<std::uint32_t>::max()) {
        setError(error, "model generation space exhausted");
        return std::nullopt;
    }
    const std::uint32_t generation =
        generation_found == last_generation_by_id_.end()
            ? 1
            : generation_found->second + 1;

    auto entry = std::make_shared<ModelRegistryEntry>();
    entry->registration_order = next_registration_order_++;
    entry->generation = generation;
    entry->registration = registration;
    entry->context_state = ModelContextState::Registered;

    auto state = std::make_shared<ModelHandleState>();
    state->entry = std::move(entry);
    entries_by_id_.emplace(
        state->entry->registration.model_id, state);
    last_generation_by_id_[state->entry->registration.model_id] = generation;
    return ModelHandle(std::move(state));
}

std::optional<ModelHandle> ModelRegistry::beginReplacement(
    ModelHandle handle,
    const ModelRegistration& registration,
    std::string* error) {
    if (!validateRegistration(registration, error)) return std::nullopt;
    if (!handle) {
        setError(error, "model handle is invalid");
        return std::nullopt;
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto current_snapshot = handle.entry();
    if (!current_snapshot) {
        setError(error, "model handle has no entry");
        return std::nullopt;
    }
    const auto found =
        entries_by_id_.find(current_snapshot->registration.model_id);
    if (found == entries_by_id_.end() || found->second != handle.state_) {
        setError(error, "model handle was not found");
        return std::nullopt;
    }

    const auto& current = current_snapshot;
    if (registration.model_id != current->registration.model_id) {
        setError(error, "replacement model_id does not match handle");
        return std::nullopt;
    }
    if (current->generation == std::numeric_limits<std::uint32_t>::max()) {
        setError(error, "model generation space exhausted");
        return std::nullopt;
    }

    auto replacement = std::make_shared<ModelRegistryEntry>();
    replacement->registration_order = current->registration_order;
    replacement->generation = current->generation + 1;
    replacement->registration = registration;
    replacement->context_state = ModelContextState::Loading;
    auto replacement_state = std::make_shared<ModelHandleState>();
    replacement_state->entry = std::move(replacement);
    found->second = replacement_state;
    last_generation_by_id_[registration.model_id] =
        replacement_state->entry->generation;
    return ModelHandle(std::move(replacement_state));
}

bool ModelRegistry::updateContext(
    ModelHandle handle,
    std::uint32_t expected_generation,
    ModelContextState state,
    std::vector<TensorDescriptor> inputs,
    std::vector<TensorDescriptor> outputs,
    std::string last_error) {
    if (!handle || expected_generation == 0) {
        return false;
    }
    if (state == ModelContextState::Ready &&
        (inputs.empty() || outputs.empty() || !last_error.empty())) {
        return false;
    }
    if (state == ModelContextState::Failed && last_error.empty()) return false;
    if (state == ModelContextState::Registered) return false;

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto current_snapshot = handle.entry();
    if (!current_snapshot ||
        current_snapshot->generation != expected_generation ||
        !validStateTransition(current_snapshot->context_state, state)) {
        return false;
    }
    const auto found =
        entries_by_id_.find(current_snapshot->registration.model_id);
    if (found == entries_by_id_.end() || found->second != handle.state_) {
        return false;
    }

    auto updated = std::make_shared<ModelRegistryEntry>(*current_snapshot);
    updated->context_state = state;
    updated->inputs = std::move(inputs);
    updated->outputs = std::move(outputs);
    updated->last_error = std::move(last_error);
    {
        std::unique_lock<std::shared_mutex> state_lock(handle.state_->mutex);
        if (handle.state_->entry != current_snapshot) return false;
        handle.state_->entry = std::move(updated);
    }
    return true;
}

std::optional<ModelHandle> ModelRegistry::find(std::string_view model_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto found = entries_by_id_.find(std::string(model_id));
    if (found == entries_by_id_.end()) return std::nullopt;
    return ModelHandle(found->second);
}

ModelRegistry::EntryPtr ModelRegistry::get(ModelHandle handle) const {
    return handle.entry();
}

std::vector<ModelRegistry::EntryPtr> ModelRegistry::snapshot() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<EntryPtr> entries;
    entries.reserve(entries_by_id_.size());
    for (const auto& item : entries_by_id_) {
        const auto entry = ModelHandle(item.second).entry();
        if (entry) entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const EntryPtr& lhs,
                                                  const EntryPtr& rhs) {
        return lhs->registration_order < rhs->registration_order;
    });
    return entries;
}

std::size_t ModelRegistry::size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return entries_by_id_.size();
}

void ModelRegistry::clear() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    entries_by_id_.clear();
}

const char* modelContextStateName(ModelContextState state) {
    switch (state) {
        case ModelContextState::Registered: return "registered";
        case ModelContextState::Loading: return "loading";
        case ModelContextState::Ready: return "ready";
        case ModelContextState::Failed: return "failed";
        case ModelContextState::Retired: return "retired";
    }
    return "unknown";
}

}  // namespace pipeline
