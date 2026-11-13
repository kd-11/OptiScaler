#include "pch.h"
#include "MlDnSettings.h"

#include <atomic>
#include <mutex>

static std::mutex settingsMutex;
static std::map<std::string, double> saved;
static std::atomic<uint64_t> revision { 1 };

void MlDnSettings::Replace(std::map<std::string, double> values)
{
    std::lock_guard lock(settingsMutex);
    saved = std::move(values);
    revision++;
}

std::map<std::string, double> MlDnSettings::All()
{
    std::lock_guard lock(settingsMutex);
    return saved;
}

void MlDnSettings::Set(const std::string& key, double value)
{
    std::lock_guard lock(settingsMutex);

    if (const auto it = saved.find(key); it != saved.end() && it->second == value)
        return;

    saved[key] = value;
    revision++;
}

void MlDnSettings::Erase(const std::string& key)
{
    std::lock_guard lock(settingsMutex);

    if (saved.erase(key) > 0)
        revision++;
}

void MlDnSettings::ErasePrefix(const std::string& prefix)
{
    std::lock_guard lock(settingsMutex);

    if (std::erase_if(saved, [&](const auto& entry) { return entry.first.rfind(prefix, 0) == 0; }) > 0)
        revision++;
}

uint64_t MlDnSettings::Revision() { return revision.load(); }
