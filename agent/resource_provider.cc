#include "agent/resource_provider.h"

#include <utility>

namespace drex::agent {

bool ProviderResult::ok() const { return error.empty(); }

ProviderResult ProviderResult::Success(ProviderInventory inventory) {
    ProviderResult result;
    result.inventory = std::move(inventory);
    return result;
}

ProviderResult ProviderResult::Failure(std::string error) {
    ProviderResult result;
    result.error = std::move(error);
    return result;
}

} // namespace drex::agent
