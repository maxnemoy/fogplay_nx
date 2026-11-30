#pragma once

#include "features/vkplay/domain/models.hpp"
#include <memory>

namespace fog::vkplay {

class StateStorage {
public:
    virtual ~StateStorage() = default;
    virtual std::optional<SavedState> load() = 0;
    virtual void save(const SavedState&) = 0;
};

std::shared_ptr<StateStorage> makeStateStorage(const std::string& path);
bool validSavedState(const SavedState&) noexcept;

}
