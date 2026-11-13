#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>

// [MLDN.Settings]: the tunables the player changed from their defaults, by contract key (v7.detail.mode=4).
// Written by the menu, applied by MlDnFeatureDx12 on the render thread to the keys the running model exposes (a key
// another version doesn't list stays saved but isn't applied). Thread safe.
namespace MlDnSettings
{
void Replace(std::map<std::string, double> values); // from the ini
std::map<std::string, double> All();

void Set(const std::string& key, double value);
void Erase(const std::string& key);
void ErasePrefix(const std::string& prefix); // "v7." = every saved value of the family

// Changes with every Set / Erase / Replace, so the feature applies only when something changed
uint64_t Revision();
} // namespace MlDnSettings
