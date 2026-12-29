// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <dylib.hpp>
#include <functional>
#if defined(__linux__)
#include <dlfcn.h>
#endif
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "adapter/adapter_plugin.h"
#include "adapter/base_adapter.h"
#include "device/device_plugin.h"
#include "device/device_plugin_host.h"
#include "device/device_plugin_validation.h"
#include "encos/driver_manager.h"
#include "encos/encos_driver.h"
#include "encos_hidden_device_types.generated.h"
#include "encos_hidden_plugin_types.generated.h"
#include "external/json.hpp"
#include "platform/log.h"
#include "platform/os.h"
#include "platform/sync.h"

namespace encos {

std::map<std::string, std::shared_ptr<dylib::library>> loaded_plugins;
platform::Mutex plugin_loader_mutex;
// 注意：dylib::get_function<T> 返回 T*，因此这里的 T 必须是函数类型本身而非函数指针类型
using CreateAdapterFunc = BaseAdapter*(const char*, const char*, int);
using CreateAdapterExtendFunc = BaseAdapter*(const char*, const char*, int, const char*);

struct LoadedDevicePlugin {
    platform::fs::path path;
    std::shared_ptr<dylib::library> library;
};
std::map<std::string, LoadedDevicePlugin> loaded_device_plugins;
platform::Mutex device_plugin_loader_mutex;

namespace {

std::atomic<bool> include_system_device_plugins{false};

std::vector<platform::fs::path> DevicePluginDirs() {
    std::vector<platform::fs::path> dirs{platform::PluginDir()};
#if defined(__linux__)
    if (include_system_device_plugins.load()) {
        for (const platform::fs::path& dir : {platform::fs::path(ENCOS_PLUGIN_INSTALL_PATH),
                                              platform::fs::path("/usr/lib/encosPlugins"),
                                              platform::fs::path("/usr/local/lib/encosPlugins")}) {
            if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
                dirs.push_back(dir);
            }
        }
    }
#endif
    return dirs;
}

template <typename Function>
Function* LoadPluginFunction(dylib::library& library, const char* name) {
#if defined(__linux__)
    // 插件入口为精确的 C 符号；缺失的可选入口不应触发 C++ 符号枚举。
    // dylib 的 ELF 枚举依赖节布局，修改 RPATH 后该假设不成立。
    dlerror();
    auto* symbol = dlsym(library.native_handle(), name);
    const auto* error = dlerror();
    if (error != nullptr || symbol == nullptr) {
        throw dylib::symbol_not_found(name, error != nullptr ? error : "Null plugin symbol");
    }
    return reinterpret_cast<Function*>(symbol);
#else
    return library.get_function<Function>(name);
#endif
}

bool IsHiddenAdapterType(const std::string& adapter_type) {
    for (const auto& hidden : kHiddenAdapterTypes) {
        if (hidden == adapter_type) {
            return true;
        }
    }
    return false;
}

bool IsHiddenDeviceType(const std::string& device_type) {
    for (const auto& hidden : kHiddenDeviceTypes) {
        if (hidden == device_type) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<dylib::library> AcquireDeviceLibrary(const std::string& device_type,
                                                     const platform::fs::path& plugin_path) {
    {
        platform::LockGuard<platform::Mutex> lock(device_plugin_loader_mutex);
        const auto cached = loaded_device_plugins.find(device_type);
        if (cached != loaded_device_plugins.end()) {
            if (cached->second.path != plugin_path) {
                throw std::runtime_error(
                    "PluginLoader: Device type already loaded from another path: " + device_type);
            }
            return cached->second.library;
        }
    }
    if (!platform::fs::exists(plugin_path)) {
        throw std::runtime_error("PluginLoader: Device plugin file not found: " +
                                 plugin_path.string());
    }
    // dlopen MUST 在锁外执行，避免慢插件阻塞其它线程的设备创建。
    return std::make_shared<dylib::library>(plugin_path.string());
}

const DeviceDriverDescriptorV1* ResolveDeviceDriverFromPath(const std::string& device_type,
                                                            const platform::fs::path& plugin_path) {
    const auto path = platform::fs::canonical(plugin_path);
    const auto library = AcquireDeviceLibrary(device_type, path);
    const DeviceDriverDescriptorV1* (*factory)() = nullptr;
    try {
        factory =
            LoadPluginFunction<const DeviceDriverDescriptorV1*()>(*library, "MakeDeviceDriver");
    } catch (const std::exception&) {
        throw std::runtime_error(
            "PluginLoader: Failed to find MakeDeviceDriver function in device plugin " +
            device_type);
    }
    if (factory == nullptr) {
        throw std::runtime_error(
            "PluginLoader: Failed to find MakeDeviceDriver function in device plugin " +
            device_type);
    }
    const DeviceDriverDescriptorV1* descriptor = factory();
    ValidateDeviceDescriptor(device_type, descriptor);
    platform::LockGuard<platform::Mutex> lock(device_plugin_loader_mutex);
    const auto result =
        loaded_device_plugins.try_emplace(device_type, LoadedDevicePlugin{path, library});
    if (result.first->second.path != path) {
        throw std::runtime_error("PluginLoader: Device type already loaded from another path: " +
                                 device_type);
    }
    return descriptor;
}

const DeviceDriverDescriptorV1* LoadDeviceDriver(const std::string& device_type) {
    if (device_type.empty() || device_type.find_first_of("/\\:") != std::string::npos ||
        device_type.find('\0') != std::string::npos) {
        throw std::invalid_argument("Invalid device plugin type");
    }
    const auto dirs = DevicePluginDirs();
    for (const auto& dir : dirs) {
        const auto path = platform::DeviceLibraryPath(dir, device_type);
        std::error_code error;
        if (platform::fs::is_regular_file(path, error)) {
            return ResolveDeviceDriverFromPath(device_type, path);
        }
    }
    throw std::runtime_error("PluginLoader: Device plugin file not found: " +
                             platform::DeviceLibraryPath(dirs.front(), device_type).string());
}

DeviceControlV1* FindDeviceControl(const std::string& type) {
    std::shared_ptr<dylib::library> library;
    {
        platform::LockGuard<platform::Mutex> lock(device_plugin_loader_mutex);
        library = loaded_device_plugins.at(type).library;
    }
    try {
        return LoadPluginFunction<DeviceControlV1>(*library, "InvokeDeviceControlV1");
    } catch (const std::exception&) {
        return nullptr;
    }
}

}  // namespace

const DeviceDriverDescriptorV1* LookupDeviceDriver(const std::string& device_type) {
    return LoadDeviceDriver(device_type);
}

nlohmann::json InvokeDeviceControl(Device* device, const std::string& operation,
                                   const nlohmann::json& args) {
    if (device == nullptr || operation.empty() || operation.find('\0') != std::string::npos) {
        throw std::invalid_argument("Invalid device or control operation");
    }
    auto guard = device->AcquireOperation();
    const auto& type = device->Type();
    auto* control = FindDeviceControl(type);
    if (control == nullptr) {
        throw std::runtime_error("Device plugin does not provide control: " + type);
    }
    nlohmann::json result;
    control(*device, operation.c_str(), args, result);
    return result;
}

namespace {
const bool device_driver_resolver_registered = []() {
    SetDeviceDriverResolver(&LookupDeviceDriver);
    return true;
}();
}  // namespace

BaseAdapter* EncosDriverManager::CreateAdapter(const std::string& adapter_type,
                                               const std::string& interface_name,
                                               const std::string& logger_name,
                                               encos::LogLevel log_level) {
    return CreateAdapter(adapter_type, interface_name, logger_name, log_level,
                         nlohmann::json::object());
}

BaseAdapter* EncosDriverManager::CreateAdapter(const std::string& adapter_type,
                                               const std::string& interface_name,
                                               const std::string& logger_name_,
                                               encos::LogLevel log_level,
                                               const nlohmann::json& extend) {
    if (!extend.is_object()) {
        throw std::runtime_error(
            "PluginLoader: adapter extend configuration MUST be a JSON object");
    }
    const std::string extend_json = extend.dump();
    // 空信封不触发增量更新，使工厂收到的配置串与既有行为逐字节一致。
    const std::string update_json = extend.empty() ? std::string{} : extend_json;
    auto* adapter = CreateTypedAdapter(adapter_type, interface_name, update_json, [=]() {
        platform::LockGuard<platform::Mutex> lock(plugin_loader_mutex);
        std::string logger_name = logger_name_;
        if (logger_name.empty()) {
            logger_name = adapter_type + "Adapter";
        }
        auto it = loaded_plugins.find(adapter_type);
        if (it == loaded_plugins.end()) {
            const auto plugin_dir = platform::PluginDir();
            const auto plugin_path = platform::PluginLibraryPath(plugin_dir, adapter_type);
            if (!platform::fs::exists(plugin_path)) {
                throw std::runtime_error("PluginLoader: Plugin file not found: " +
                                         plugin_path.string());
            }
            auto library = std::make_shared<dylib::library>(plugin_path.string());
            it = loaded_plugins.emplace(adapter_type, std::move(library)).first;
        }
        // 优先使用支持 extend 的入口。新增符号缺失是正常情况，回退到旧入口。
        try {
            auto create_extend =
                LoadPluginFunction<CreateAdapterExtendFunc>(*it->second, "MakeAdapterV2");
            if (create_extend != nullptr) {
                return (*create_extend)(interface_name.c_str(), logger_name.c_str(),
                                        LogLevelToInt(log_level), extend_json.c_str());
            }
        } catch (const dylib::symbol_not_found&) {
            // 插件未导出 MakeAdapterV2，走下方回退路径
        }
        auto create_func = LoadPluginFunction<CreateAdapterFunc>(*it->second, "MakeAdapter");
        if (create_func == nullptr) {
            throw std::runtime_error(
                "PluginLoader: Failed to find MakeAdapter function in plugin " + adapter_type);
        }
        if (!extend.empty()) {
            CreateLogger("PluginLoader", LogLevel::Warn)
                ->warn(
                    "Adapter plugin '{}' does not export MakeAdapterV2; the provided extend "
                    "configuration was ignored",
                    adapter_type);
        }
        return (*create_func)(interface_name.c_str(), logger_name.c_str(),
                              LogLevelToInt(log_level));
    });
    return adapter;
}

void SetPluginPath(const std::string& path) {
    SetPluginPath(path, false);
}

void SetPluginPath(const std::string& path, bool system_device_plugins) {
    platform::SetEnv("ENCOS_PLUGIN_PATH", path);
    include_system_device_plugins.store(system_device_plugins);
}

std::vector<std::string> GetAvailableAdapterTypes() {
    std::vector<std::string> adapter_types;
    auto plugin_dir = platform::PluginDir();
    if (platform::fs::exists(plugin_dir) && platform::fs::is_directory(plugin_dir)) {
        for (const auto& entry : platform::fs::directory_iterator(plugin_dir)) {
            if (platform::fs::is_regular_file(entry.path())) {
                std::string filename = entry.path().filename().string();
                std::string adapter_type;
#ifdef _WIN32
                const std::string suffix = "Plugin.dll";
                if (filename.size() > suffix.size() &&
                    filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    adapter_type = filename.substr(0, filename.size() - suffix.size());
                }
#else
                const std::string prefix = "lib";
                const std::string suffix = "Plugin.so";
                if (filename.size() > prefix.size() + suffix.size() &&
                    filename.compare(0, prefix.size(), prefix) == 0 &&
                    filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    adapter_type = filename.substr(prefix.size(),
                                                   filename.size() - prefix.size() - suffix.size());
                }
#endif
                if (adapter_type.empty()) {
                    continue;
                }
                if (IsHiddenAdapterType(adapter_type)) {
                    continue;
                }
                try {
                    auto library = std::make_shared<dylib::library>(entry.path().string());
                    auto create_func =
                        LoadPluginFunction<CreateAdapterFunc>(*library, "MakeAdapter");
                    if (create_func) {
                        adapter_types.push_back(adapter_type);
                    }
                } catch (const std::exception& e) {
                    // Ignore loading errors
                }
            }
        }
    }
    std::sort(adapter_types.begin(), adapter_types.end());
    return adapter_types;
}

namespace {
std::vector<std::string> DiscoverDeviceTypes(bool require_control) {
    std::vector<std::string> device_types;
    std::set<std::string> candidates;
    for (const auto& dir : DevicePluginDirs()) {
        std::error_code error;
        auto entry = platform::fs::directory_iterator(dir, error);
        for (; !error && entry != platform::fs::directory_iterator{}; entry.increment(error)) {
            std::error_code status_error;
            if (!entry->is_regular_file(status_error)) {
                continue;
            }
            const auto filename = entry->path().filename().string();
#ifdef _WIN32
            constexpr std::string_view prefix = "";
            constexpr std::string_view suffix = "Device.dll";
#else
            constexpr std::string_view prefix = "lib";
            constexpr std::string_view suffix = "Device.so";
#endif
            if (filename.size() <= prefix.size() + suffix.size() ||
                filename.compare(0, prefix.size(), prefix) != 0 ||
                filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) != 0) {
                continue;
            }
            candidates.insert(
                filename.substr(prefix.size(), filename.size() - prefix.size() - suffix.size()));
        }
    }
    for (const auto& device_type : candidates) {
        if (IsHiddenDeviceType(device_type)) {
            continue;
        }
        try {
            LoadDeviceDriver(device_type);
            if (!require_control || FindDeviceControl(device_type) != nullptr) {
                device_types.push_back(device_type);
            }
        } catch (const std::exception&) {
            // Skip plugins that cannot be loaded or fail descriptor validation
        }
    }
    return device_types;
}
}  // namespace

std::vector<std::string> GetAvailableDeviceTypes() {
    return DiscoverDeviceTypes(false);
}

std::vector<std::string> GetControllableDeviceTypes() {
    return DiscoverDeviceTypes(true);
}

namespace {

std::map<std::string, std::shared_ptr<dylib::library>> interface_plugins;
platform::Mutex interface_plugin_mutex;

void AppendInterface(const char* name, void* context) {
    if (name != nullptr) {
        static_cast<std::vector<std::string>*>(context)->emplace_back(name);
    }
}

// 每个适配器插件都必须导出 EnumerateInterfaces，由插件自行决定枚举策略。
std::vector<std::string> EnumeratePluginInterfaces(const std::string& adapter_type) {
    const auto plugin_dir = platform::PluginDir();
    const auto plugin_path = platform::PluginLibraryPath(plugin_dir, adapter_type);
    if (!platform::fs::exists(plugin_path)) {
        throw std::runtime_error("PluginLoader: Plugin file not found: " + plugin_path.string());
    }
    std::shared_ptr<dylib::library> library;
    {
        platform::LockGuard<platform::Mutex> lock(interface_plugin_mutex);
        auto it = interface_plugins.find(adapter_type);
        if (it == interface_plugins.end()) {
            it = interface_plugins
                     .emplace(adapter_type, std::make_shared<dylib::library>(plugin_path.string()))
                     .first;
        }
        library = it->second;
    }
    EnumerateAdapterInterfacesFunc* enumerate = nullptr;
    try {
        enumerate =
            LoadPluginFunction<EnumerateAdapterInterfacesFunc>(*library, "EnumerateInterfaces");
    } catch (const std::exception&) {
        throw std::runtime_error(
            "PluginLoader: Failed to find EnumerateInterfaces function in "
            "plugin " +
            adapter_type);
    }
    if (enumerate == nullptr) {
        throw std::runtime_error(
            "PluginLoader: Failed to find EnumerateInterfaces function in "
            "plugin " +
            adapter_type);
    }
    std::vector<std::string> interfaces;
    enumerate(&AppendInterface, &interfaces);
    return interfaces;
}

}  // namespace

std::vector<std::string> GetAvailableInterface(const std::string& adapter_type) {
    auto interfaces = EnumeratePluginInterfaces(adapter_type);
    std::sort(interfaces.begin(), interfaces.end());
    return interfaces;
}

void ClearLogger() {
    ClearLoggers();
}

}  // namespace encos
