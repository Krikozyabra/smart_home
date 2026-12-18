#pragma once

#include "nlu/NluTypes.h"

#include <string_view>

namespace smart_home {
class OperationDescriptor;
}

namespace smart_home::nlu::detail {

using ActionList = std::vector<NluAction>;

bool validPolicy(AmbiguityPolicy policy) noexcept;
const RoomSnapshot *findRoom(const HomeContextSnapshot &context,
                             std::string_view id);
const DeviceSnapshot *findDevice(const HomeContextSnapshot &context,
                                 DeviceId id);
bool hasAbility(const DeviceSnapshot &device, std::string_view ability);
bool eligible(const DeviceSnapshot &device, std::string_view room,
              std::string_view ability);
std::vector<DeviceId> eligibleDevices(const HomeContextSnapshot &context,
                                      std::string_view room,
                                      std::string_view ability);
const OperationDescriptor *findOperation(std::string_view ability_id,
                                         std::string_view operation_id);
bool validPending(const PendingClarification &pending,
                  const HomeContextSnapshot &context);
ActionList reject(std::string reason);
bool isDialogueAction(const NluAction &action);
ActionList validateActions(ActionList actions,
                           const HomeContextSnapshot &context,
                           const actions::ActionCatalog &services);

} // namespace smart_home::nlu::detail
