#include "pch.h"
#include "MlDnSdk.h"

#ifdef MLDN_CAPTURE
// The developer build of nr_mldn.dll: model blobs and the developer instance flag (capture builds only)
#include <developer/nr_mldn_developer.h>
#endif

#include "Config.h"
#include "Util.h"

#include <filesystem>
#include <mutex>

static std::mutex sdkMutex;
static std::mutex instanceMutex; // after sdkMutex when both are held
static bool tried = false;
static bool developer = false;
static std::string loadError;
static MlDnLoader loader {};
static MlDnInstance instance = nullptr;

#ifdef MLDN_CAPTURE
static MlDnDeveloperLoader developerApi {};
static bool developerDll = false; // the loaded nr_mldn.dll is the developer build
#endif

static ID3D12Device* modelsDevice = nullptr;
static bool modelsListed = false;
static std::vector<MlDnSdk::Model> models;

static void MLDN_CALL SdkLog(void*, uint32_t level, const char* message)
{
    switch (level)
    {
    case MLDN_LOG_ERROR:
        LOG_ERROR("[MLDN] {}", message);
        break;

    case MLDN_LOG_WARNING:
        LOG_WARN("[MLDN] {}", message);
        break;

    case MLDN_LOG_INFO:
        LOG_INFO("[MLDN] {}", message);
        break;

    default:
        LOG_DEBUG("[MLDN] {}", message);
        break;
    }
}

std::string MlDnSdk::VersionString(uint32_t packed)
{
    return std::format("{}.{}.{}", MLDN_VERSION_MAJOR(packed), MLDN_VERSION_MINOR(packed), MLDN_VERSION_PATCH(packed));
}

#ifdef MLDN_CAPTURE
// Model blobs: developer tools, capture builds only
static bool RegisterLocked(const std::filesystem::path& path, std::string* result)
{
    std::string why;
    std::vector<char> bytes;

    if (FILE* file = _wfopen(path.wstring().c_str(), L"rb"); file != nullptr)
    {
        std::fseek(file, 0, SEEK_END);
        const long size = std::ftell(file);
        std::fseek(file, 0, SEEK_SET);

        if (size > 0)
        {
            bytes.resize((size_t) size);

            if (std::fread(bytes.data(), 1, bytes.size(), file) != bytes.size())
                bytes.clear();
        }

        std::fclose(file);
    }

    MlDnModelSelector id {};

    if (bytes.empty())
    {
        why = "can't read the file";
    }
    else
    {
        std::lock_guard lock(instanceMutex);

        if (developerApi.RegisterModel(instance, bytes.data(), bytes.size(), &id) < MLDN_SUCCESS)
            why = loader.GetLastError();
    }

    if (!why.empty())
    {
        LOG_ERROR("[MLDN] model blob {} not registered: {}", path.string(), why);

        if (result != nullptr)
            *result = why;

        return false;
    }

    modelsListed = false; // listed again with the new model

    LOG_INFO("[MLDN] model blob {} registered as v{} {}", path.string(), id.family, MlDnSdk::VersionString(id.version));

    if (result != nullptr)
        *result = std::format("v{} {}", id.family, MlDnSdk::VersionString(id.version));

    return true;
}
#endif

static bool LoadLocked()
{
    if (tried)
        return instance != nullptr;

    tried = true;

    // With OptiScaler's other DLLs (the OptiScaler folder when there is one), else next to OptiScaler itself
    auto path = std::filesystem::path(Config::Instance()->MainDllPath.value()) / MLDN_DLL_NAME;

    if (!std::filesystem::exists(path))
        path = Util::DllPath().parent_path() / MLDN_DLL_NAME;

    if (!std::filesystem::exists(path))
    {
        loadError = MLDN_DLL_NAME " not found";
        LOG_INFO("[MLDN] {} not found in {} or next to OptiScaler, the MLDN backend is unavailable", MLDN_DLL_NAME,
                 wstring_to_string(Config::Instance()->MainDllPath.value()));
        return false;
    }

    const auto opened = mldnLoaderOpen(&loader, path.wstring().c_str());

    if (opened != MLDN_SUCCESS)
    {
        loadError = opened == MLDN_ERROR_INCOMPATIBLE_VERSION
                        ? std::format("{} serves another contract than {}", MLDN_DLL_NAME, MLDN_CONTRACT_VERSION_STRING)
                        : std::format("{} could not be loaded", MLDN_DLL_NAME);
        LOG_ERROR("[MLDN] {} ({})", loadError, (int) opened);
        return false;
    }

    MlDnInstanceCreateInfo info {};
    info.sType = MLDN_STYPE_INSTANCE_CREATE_INFO;
    info.size = sizeof(info);
    info.contractVersion = MLDN_CONTRACT_VERSION;
    info.appName = "OptiScaler";
    info.logCallback = SdkLog;

#ifdef MLDN_CAPTURE
    // Model blobs only with developer tools on and the developer build of the DLL, the player's tunables either way
    developerDll = mldnDeveloperLoaderOpen(&developerApi, &loader) == MLDN_SUCCESS;
    developer = developerDll && Config::Instance()->RRDeveloperTools.value_or_default();
    info.flags = developer ? MLDN_INSTANCE_FLAG_DEVELOPER : 0u;

    if (!developerDll && Config::Instance()->RRDeveloperTools.value_or_default())
        LOG_WARN("[MLDN] {} is the public build: model blobs and the tuning / debug keys need its developer build",
                 path.string());
#endif

    const auto created = loader.CreateInstance(&info, &instance);

    if (created < MLDN_SUCCESS || instance == nullptr)
    {
        loadError = std::format("{} refused the instance: {}", MLDN_DLL_NAME, loader.GetLastError());
        LOG_ERROR("[MLDN] {}", loadError);
        instance = nullptr;
#ifdef MLDN_CAPTURE
        developerApi = {};
        developerDll = developer = false;
#endif
        mldnLoaderClose(&loader);
        return false;
    }

    LOG_INFO("[MLDN] {} loaded: {}, contract {}, {} embedded model(s){}", path.string(), loader.runtime.build,
             MlDnSdk::VersionString(loader.runtime.contractVersion), loader.runtime.modelCount,
             developer ? ", developer tools on" : "");

#ifdef MLDN_CAPTURE
    if (developer)
    {
        const std::string list = Config::Instance()->MLDNExternalModels.value_or("");

        for (size_t start = 0; start < list.size();)
        {
            const size_t end = std::min(list.find('|', start), list.size());

            if (end > start)
                RegisterLocked(string_to_wstring(list.substr(start, end - start)), nullptr);

            start = end + 1;
        }
    }
#endif

    return true;
}

bool MlDnSdk::Load(std::string* reason)
{
    std::lock_guard lock(sdkMutex);

    const bool loaded = LoadLocked();

    if (!loaded && reason != nullptr)
        *reason = loadError;

    return loaded;
}

const MlDnLoader* MlDnSdk::Api()
{
    std::lock_guard lock(sdkMutex);
    return instance != nullptr ? &loader : nullptr;
}

MlDnInstance MlDnSdk::Instance()
{
    std::lock_guard lock(sdkMutex);
    return instance;
}

std::string MlDnSdk::Version()
{
    std::lock_guard lock(sdkMutex);

    if (instance == nullptr)
        return {};

    return std::format("{}, contract {}", loader.runtime.build, VersionString(loader.runtime.contractVersion));
}

const MlDnSdk::Model* MlDnSdk::AutoPick(const std::vector<Model>& models, uint32_t preference)
{
    const uint32_t role = preference == MLDN_MODEL_AUTO_PREFER_PERFORMANCE ? MLDN_MODEL_AUTO_ROLE_PERFORMANCE
                          : preference == MLDN_MODEL_AUTO_PREFER_QUALITY   ? MLDN_MODEL_AUTO_ROLE_QUALITY
                                                                           : 0u;
    const Model* best = nullptr;

    for (const auto& model : models)
    {
        if (model.status != MLDN_MODEL_STATUS_STABLE || (role != 0 && (model.autoRoles & role) == 0))
            continue;

        if (best == nullptr || model.id.family > best->id.family ||
            (model.id.family == best->id.family && model.id.version > best->id.version))
            best = &model;
    }

    return best != nullptr || role == 0 ? best : AutoPick(models, MLDN_MODEL_AUTO_DEFAULT);
}

std::vector<MlDnSdk::Model> MlDnSdk::Models(ID3D12Device* device)
{
    std::lock_guard lock(sdkMutex);

    if (!LoadLocked())
        return {};

    if (modelsListed && modelsDevice == device)
        return models;

    MlDnD3D12Device dev {};
    dev.sType = MLDN_STYPE_D3D12_DEVICE;
    dev.size = sizeof(dev);
    dev.device = device;

    std::vector<MlDnModelInfo> infos;
    uint32_t count = 0;

    {
        // The verdict looks at the adapter, it has to see the real one
        ScopedSkipSpoofingThread skipSpoofing {};
        std::lock_guard instanceLock(instanceMutex);

        if (loader.EnumerateModels(instance, device ? &dev : nullptr, &count, nullptr) >= MLDN_SUCCESS && count > 0)
        {
            infos.resize(count);

            for (auto& info : infos)
            {
                info.sType = MLDN_STYPE_MODEL_INFO;
                info.size = sizeof(info);
            }

            if (loader.EnumerateModels(instance, device ? &dev : nullptr, &count, infos.data()) < MLDN_SUCCESS)
                count = 0;
        }
    }

    models.clear();

    for (uint32_t i = 0; i < count; i++)
    {
        const auto& info = infos[i];
        Model m;
        m.id = info.id;
        m.displayName = info.displayName ? info.displayName : "MLDN";
#ifdef MLDN_CAPTURE
        m.name = std::format("{} {}", m.displayName, VersionString(info.id.version));
#else
        m.name = m.displayName;
#endif
        m.build = info.build ? info.build : "";
        m.status = info.status;
        m.verdict = info.verdict;
        m.capabilities = info.capabilities;
        m.settingCount = info.settingCount;
        m.autoRoles = info.autoRoles;
        m.verdictReason = info.verdictReason ? info.verdictReason : "";
        models.push_back(m);

        LOG_INFO("[MLDN] model {} ({}), status {}, verdict {}{}", m.name, m.build, m.status, m.verdict,
                 m.verdictReason.empty() ? "" : ": " + m.verdictReason);
    }

    modelsDevice = device;
    modelsListed = true;

    return models;
}

#ifdef MLDN_CAPTURE
bool MlDnSdk::Developer()
{
    std::lock_guard lock(sdkMutex);
    return instance != nullptr && developer;
}

bool MlDnSdk::DeveloperDll()
{
    std::lock_guard lock(sdkMutex);
    return instance != nullptr && developerDll;
}

bool MlDnSdk::RegisterModel(const std::wstring& path, std::string* result)
{
    std::lock_guard lock(sdkMutex);

    if (!LoadLocked())
    {
        if (result != nullptr)
            *result = loadError;

        return false;
    }

    if (!developer)
    {
        if (result != nullptr)
            *result = developerDll ? "developer tools were off when the game started"
                                   : "this nr_mldn.dll is the public build, model blobs need its developer build";

        return false;
    }

    return RegisterLocked(path, result);
}
#endif

std::unique_lock<std::mutex> MlDnSdk::InstanceLock() { return std::unique_lock(instanceMutex); }

bool MlDnSdk::Usable(ID3D12Device* device, std::string* reason)
{
    std::string why;

    if (!Load(&why))
    {
        if (reason != nullptr)
            *reason = why;

        return false;
    }

    const auto list = Models(device);

    for (const auto& m : list)
    {
        if (m.verdict == MLDN_VERDICT_COMPATIBLE)
            return true;
    }

    if (reason != nullptr)
        *reason = list.empty() ? "No MLDN model in nr_mldn.dll" : list.front().verdictReason;

    return false;
}
