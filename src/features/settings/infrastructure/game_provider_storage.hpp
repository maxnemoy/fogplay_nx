#pragma once
#include "core/domain/identity.hpp"
#include <string>

namespace fog::settings {
ProviderId loadGameProvider(const std::string& path);
void saveGameProvider(const std::string& path, ProviderId provider);
}
