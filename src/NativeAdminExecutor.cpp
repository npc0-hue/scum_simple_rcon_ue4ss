#include "NativeAdminExecutor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Windows.h>

#include <UnrealDef.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObjectArray.hpp>
#include <Unreal/UObjectGlobals.hpp>

namespace
{
    using RC::Unreal::FBoolProperty;
    using RC::Unreal::FArrayProperty;
    using RC::Unreal::FClassProperty;
    using RC::Unreal::FImplementedInterface;
    using RC::Unreal::FIntProperty;
    using RC::Unreal::FProperty;
    using RC::Unreal::FScriptArrayHelper;
    using RC::Unreal::FString;
    using RC::Unreal::FStrProperty;
    using RC::Unreal::UClass;
    using RC::Unreal::UFunction;
    using RC::Unreal::UObject;

    // Resolve the executor from the live AdminCommand CDO vtables. The response
    // method prologue is checked so that the adjacent executor slot is derived
    // only after a unique runtime consensus. No SCUM build fingerprint or
    // build-specific function address is compiled into the mod.
    constexpr std::array<uint8_t, 24> k_response_prologue{
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89,
        0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x59, 0x20,
    };
    constexpr std::array<size_t, 3> k_response_vtable_candidates{0x288, 0x290, 0x298};
    constexpr size_t k_max_arguments = 64;

    auto lowercase(std::string value) -> std::string
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return value;
    }

    auto normalize_verb(std::string value) -> std::string
    {
        value = lowercase(std::move(value));
        if (!value.empty() && value.front() == '#')
        {
            value.erase(value.begin());
        }
        return value;
    }

    auto is_steam_id64(std::string_view value) -> bool
    {
        return value.size() == 17 &&
               std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    }

    auto fstring_to_utf8(const FString& value) -> std::string
    {
        const auto length = value.Len();
        if (length <= 0 || length > 4096)
        {
            return {};
        }
        const auto* characters = *value;
        if (!characters)
        {
            return {};
        }
        const int bytes = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, characters, length, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0)
        {
            return {};
        }
        std::string result(static_cast<size_t>(bytes), '\0');
        ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, characters, length, result.data(), bytes, nullptr, nullptr);
        return result;
    }

    auto widen_utf8(std::string_view input, std::wstring& result) -> bool
    {
        result.clear();
        if (input.empty())
        {
            return true;
        }
        const int characters = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0);
        if (characters <= 0)
        {
            return false;
        }
        result.resize(static_cast<size_t>(characters));
        return ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), result.data(), characters) == characters;
    }

    auto tokenize(std::string_view command, std::vector<std::string>& result) -> bool
    {
        std::string current;
        bool quoted = false;
        bool escaped = false;
        bool started = false;
        for (char c : command)
        {
            if (escaped)
            {
                current.push_back(c);
                escaped = false;
                started = true;
                continue;
            }
            if (c == '\\')
            {
                escaped = true;
                started = true;
                continue;
            }
            if (c == '"')
            {
                quoted = !quoted;
                started = true;
                continue;
            }
            if (!quoted && std::isspace(static_cast<unsigned char>(c)))
            {
                if (started)
                {
                    result.emplace_back(std::move(current));
                    current.clear();
                    started = false;
                }
                continue;
            }
            current.push_back(c);
            started = true;
        }
        if (quoted)
        {
            return false;
        }
        if (escaped)
        {
            current.push_back('\\');
        }
        if (started)
        {
            result.emplace_back(std::move(current));
        }
        return true;
    }

    template <typename T>
    auto find_object(const wchar_t* path) -> T*
    {
        return RC::Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    auto class_is_child_of(UClass* candidate, UClass* expected_base) -> bool
    {
        for (auto* current = candidate; current; current = current->GetSuperClass())
        {
            if (current == expected_base)
            {
                return true;
            }
        }
        return false;
    }

    auto valid(UObject* object) -> bool
    {
        if (!object)
        {
            return false;
        }
        const auto index = object->GetInternalIndex();
        if (index < 0 || index >= RC::Unreal::FUObjectArray::GetNumElements())
        {
            return false;
        }
        auto* item = RC::Unreal::FUObjectArray::IndexToObject(index);
        return item && item->GetUObject() == object && item->IsValid(false);
    }

    auto live(UObject* object) -> bool
    {
        return valid(object) &&
               !(object->GetObjectFlags() & (RC::Unreal::RF_ClassDefaultObject | RC::Unreal::RF_ArchetypeObject));
    }

    auto safe_read(const void* source, void* target, size_t bytes) -> bool
    {
        SIZE_T completed{};
        return source && target && bytes > 0 &&
               ::ReadProcessMemory(::GetCurrentProcess(), source, target, bytes, &completed) &&
               completed == bytes;
    }

    auto object_property(UObject* object, const wchar_t* name) -> UObject*
    {
        if (!object)
        {
            return nullptr;
        }
        auto* property = RC::Unreal::CastField<RC::Unreal::FObjectPropertyBase>(object->GetPropertyByNameInChain(name));
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    auto implements_interface(UObject* object, UClass* interface_class) -> bool
    {
        if (!object || !interface_class || !object->GetClassPrivate())
        {
            return false;
        }
        try
        {
            for (auto* current = object->GetClassPrivate(); current; current = current->GetSuperClass())
            {
                for (const FImplementedInterface& item : current->GetInterfaces())
                {
                    if (item.Class == interface_class)
                    {
                        return true;
                    }
                }
            }
        }
        catch (...)
        {
            return false;
        }
        return false;
    }

    auto vtable_slot(UObject* object, size_t offset) -> uintptr_t
    {
        uintptr_t table{};
        uintptr_t function{};
        if (!safe_read(object, &table, sizeof(table)) || !table ||
            !safe_read(reinterpret_cast<void*>(table + offset), &function, sizeof(function)))
        {
            return 0;
        }
        return function;
    }

    auto function_is_executable(uintptr_t address) -> bool
    {
        MEMORY_BASIC_INFORMATION info{};
        if (!address || !::VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)))
        {
            return false;
        }
        const auto protect = info.Protect & 0xff;
        return info.AllocationBase == ::GetModuleHandleW(nullptr) && info.State == MEM_COMMIT &&
               !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
               (protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
                protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY);
    }

    auto module_rva(uintptr_t address) -> uintptr_t
    {
        const auto module = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
        return address >= module ? address - module : 0;
    }

    auto format_slot(size_t slot) -> std::string
    {
        std::ostringstream output;
        output << std::hex << slot;
        return output.str();
    }

    auto format_rva(uintptr_t rva) -> std::string
    {
        std::ostringstream output;
        output << std::hex << rva;
        return output.str();
    }

    auto get_user_id(UObject* controller, UFunction* function, std::string& steam_id) -> bool
    {
        if (!live(controller) || !function || function->GetParmsSize() != sizeof(FString))
        {
            return false;
        }
        auto* result_property = function->GetReturnProperty();
        if (!result_property || !result_property->IsA<FStrProperty>())
        {
            return false;
        }
        FString value{};
        controller->ProcessEvent(function, &value);
        const auto text = fstring_to_utf8(value);
        if (!is_steam_id64(text))
        {
            return false;
        }
        steam_id = text;
        return true;
    }
}

namespace simple_rcon
{
    struct NativeAdminExecutor::RuntimeState
    {
        UClass* admin_command_base{};
        UClass* controller_base{};
        UClass* net_connection_base{};
        UClass* prisoner_class{};
        UClass* executor_interface{};
        UFunction* get_user_id{};
        UObject* registry{};
        uintptr_t native_response{};
        size_t executor_slot{};
        size_t response_slot{};
        std::unordered_map<std::string, UObject*> verbs;
        std::string registry_detail{"not resolved yet"};
        std::string executor_detail{"not resolved yet"};
        std::string response_detail{"not resolved yet"};
        std::string context_detail{"no command executed yet"};
        bool context_network_backed{};
        bool native_faulted{};
    };

    NativeAdminExecutor::NativeAdminExecutor() : m_state(new RuntimeState{}) {}

    NativeAdminExecutor::~NativeAdminExecutor()
    {
        delete m_state;
    }

    void NativeAdminExecutor::configure(bool enabled, bool native_executor_enabled)
    {
        m_enabled = enabled;
        m_native_executor_enabled = native_executor_enabled;
    }

    void NativeAdminExecutor::on_unreal_init()
    {
        m_unreal_ready = true;
    }

    namespace
    {
        auto resolve_runtime(NativeAdminExecutor::RuntimeState& state, std::string& detail) -> bool
        {
            if (!state.admin_command_base) state.admin_command_base = find_object<UClass>(STR("/Script/SCUM.AdminCommand"));
            if (!state.controller_base) state.controller_base = find_object<UClass>(STR("/Script/SCUM.ConZPlayerController"));
            if (!state.net_connection_base) state.net_connection_base = find_object<UClass>(STR("/Script/Engine.NetConnection"));
            if (!state.prisoner_class) state.prisoner_class = find_object<UClass>(STR("/Script/SCUM.Prisoner"));
            if (!state.executor_interface) state.executor_interface = find_object<UClass>(STR("/Script/SCUM.AdminCommandExecutor"));
            if (!state.get_user_id) state.get_user_id = find_object<UFunction>(STR("/Script/SCUM.ConZPlayerController:GetUserId"));
            if (!state.admin_command_base || !state.controller_base || !state.net_connection_base ||
                !state.prisoner_class || !state.executor_interface || !state.get_user_id)
            {
                std::ostringstream output;
                output << "native command runtime unavailable:";
                if (!state.admin_command_base) output << " AdminCommand";
                if (!state.controller_base) output << " ConZPlayerController";
                if (!state.net_connection_base) output << " NetConnection";
                if (!state.prisoner_class) output << " Prisoner";
                if (!state.executor_interface) output << " AdminCommandExecutor";
                if (!state.get_user_id) output << " GetUserId";
                detail = output.str();
                return false;
            }
            return true;
        }

        auto build_registry(NativeAdminExecutor::RuntimeState& state, std::string& detail) -> bool
        {
            auto* registry_class = find_object<UClass>(STR("/Script/SCUM.AdminCommandRegistry"));
            if (!registry_class || !state.admin_command_base)
            {
                detail = "AdminCommandRegistry reflection is not loaded yet";
                return false;
            }

            if (valid(state.registry) && state.registry->IsA(registry_class) && !state.verbs.empty())
            {
                detail = state.registry_detail;
                return true;
            }

            UObject* registry{};
            auto* registry_default = registry_class->GetClassDefaultObject().Get();
            if (valid(registry_default) &&
                (registry_default->GetObjectFlags() & RC::Unreal::RF_ClassDefaultObject))
            {
                auto* default_commands = RC::Unreal::CastField<FArrayProperty>(
                    registry_default->GetPropertyByNameInChain(STR("_commands")));
                auto* default_class_inner = default_commands
                    ? RC::Unreal::CastField<FClassProperty>(default_commands->GetInner())
                    : nullptr;
                if (default_commands && default_class_inner &&
                    default_class_inner->GetElementSize() == sizeof(void*))
                {
                    FScriptArrayHelper default_values(
                        default_commands, default_commands->ContainerPtrToValuePtr<void>(registry_default));
                    if (default_values.Num() > 0 && default_values.Num() <= 4096)
                    {
                        registry = registry_default;
                    }
                }
            }
            if (!registry)
            {
                registry = RC::Unreal::UObjectGlobals::FindFirstOf(STR("AdminCommandRegistry"));
            }
            if (!valid(registry) || !registry->IsA(registry_class))
            {
                state.registry = nullptr;
                state.verbs.clear();
                detail = "AdminCommandRegistry is not ready";
                return false;
            }

            auto* commands = RC::Unreal::CastField<FArrayProperty>(registry->GetPropertyByNameInChain(STR("_commands")));
            auto* class_inner = commands ? RC::Unreal::CastField<FClassProperty>(commands->GetInner()) : nullptr;
            if (!commands || !class_inner || class_inner->GetElementSize() != sizeof(void*))
            {
                detail = "AdminCommandRegistry._commands is not a class array";
                return false;
            }

            FScriptArrayHelper values(commands, commands->ContainerPtrToValuePtr<void>(registry));
            const auto count = values.Num();
            if (count <= 0 || count > 4096)
            {
                detail = "AdminCommandRegistry command count is invalid";
                return false;
            }

            std::unordered_map<std::string, UObject*> next;
            for (int32_t i = 0; i < count; ++i)
            {
                auto* command_class = static_cast<UClass*>(class_inner->GetObjectPropertyValue(values.GetRawPtr(i)));
                if (!valid(command_class) || !class_is_child_of(command_class, state.admin_command_base))
                {
                    continue;
                }
                auto* cdo = command_class->GetClassDefaultObject().Get();
                if (!valid(cdo) || !(cdo->GetObjectFlags() & RC::Unreal::RF_ClassDefaultObject))
                {
                    continue;
                }
                auto* verb_property = RC::Unreal::CastField<FStrProperty>(cdo->GetPropertyByNameInChain(STR("_verb")));
                if (!verb_property)
                {
                    continue;
                }
                auto verb = normalize_verb(fstring_to_utf8(verb_property->GetPropertyValueInContainer(cdo)));
                if (verb.empty())
                {
                    continue;
                }
                if (!next.try_emplace(verb, cdo).second)
                {
                    detail = "AdminCommandRegistry contains duplicate verb '" + verb + "'";
                    return false;
                }
            }
            if (next.empty())
            {
                detail = "AdminCommandRegistry contains no usable AdminCommand classes";
                return false;
            }

            state.registry = registry;
            state.verbs = std::move(next);
            state.registry_detail = "registry commands=" + std::to_string(state.verbs.size());
            detail = state.registry_detail;
            return true;
        }

        auto resolve_executor(NativeAdminExecutor::RuntimeState& state, std::string& detail) -> bool
        {
            if (state.native_faulted)
            {
                detail = "native execution is disabled after an exception; restart required";
                return false;
            }
            if (!state.native_response)
            {
                std::unordered_map<size_t, size_t> response_slots;
                std::unordered_map<size_t, std::string> slot_examples;
                for (const auto slot : k_response_vtable_candidates)
                {
                    for (const auto& [verb, cdo] : state.verbs)
                    {
                        const auto response = vtable_slot(cdo, slot);
                        std::array<uint8_t, k_response_prologue.size()> prologue{};
                        if (!function_is_executable(response) ||
                            !safe_read(reinterpret_cast<const void*>(response), prologue.data(), prologue.size()) ||
                            prologue != k_response_prologue)
                        {
                            continue;
                        }
                        ++response_slots[slot];
                        if (slot_examples[slot].empty())
                        {
                            slot_examples[slot] = verb;
                        }
                    }
                }

                size_t selected_slot{};
                size_t selected_count{};
                size_t second_count{};
                for (const auto& [slot, count] : response_slots)
                {
                    if (count > selected_count)
                    {
                        second_count = selected_count;
                        selected_slot = slot;
                        selected_count = count;
                    }
                    else if (count > second_count)
                    {
                        second_count = count;
                    }
                }
                if (!selected_slot || selected_count < 2 ||
                    selected_count * 2 <= state.verbs.size() || selected_count == second_count ||
                    selected_slot < sizeof(uintptr_t))
                {
                    std::ostringstream output;
                    output << "AdminCommand response vtable consensus unavailable: verbs="
                           << state.verbs.size() << " selected_slot=0x" << format_slot(selected_slot)
                           << " response_matches=" << selected_count << " runner_up=" << second_count;
                    if (selected_slot && !slot_examples[selected_slot].empty())
                    {
                        output << " example='" << slot_examples[selected_slot] << "'";
                    }
                    detail = output.str();
                    return false;
                }

                std::unordered_map<uintptr_t, std::pair<size_t, std::string>> response_counts;
                for (const auto& [verb, cdo] : state.verbs)
                {
                    const auto response = vtable_slot(cdo, selected_slot);
                    std::array<uint8_t, k_response_prologue.size()> prologue{};
                    if (!function_is_executable(response) ||
                        !safe_read(reinterpret_cast<const void*>(response), prologue.data(), prologue.size()) ||
                        prologue != k_response_prologue)
                    {
                        continue;
                    }
                    auto& item = response_counts[response];
                    ++item.first;
                    if (item.second.empty())
                    {
                        item.second = verb;
                    }
                }
                uintptr_t selected_response{};
                std::string selected_example;
                size_t selected_response_count{};
                for (const auto& [response, item] : response_counts)
                {
                    if (item.first > selected_response_count)
                    {
                        selected_response = response;
                        selected_response_count = item.first;
                        selected_example = item.second;
                    }
                }
                if (!selected_response || selected_response_count != selected_count)
                {
                    detail = "AdminCommand response vtable slot does not resolve to one shared executable method";
                    return false;
                }

                state.response_slot = selected_slot;
                state.executor_slot = selected_slot - sizeof(uintptr_t);
                state.native_response = selected_response;
                state.response_detail = "response slot=0x" + format_slot(state.response_slot) +
                                        "; response=module+0x" + format_rva(module_rva(selected_response)) +
                                        "; responses=" + std::to_string(selected_count) + "/" +
                                        std::to_string(state.verbs.size()) +
                                        "; response_example='" + selected_example + "'";
            }
            if (!function_is_executable(state.native_response))
            {
                detail = "AdminCommand 0x290 response function is no longer executable";
                return false;
            }
            std::array<uint8_t, k_response_prologue.size()> response_prologue{};
            if (!safe_read(reinterpret_cast<const void*>(state.native_response), response_prologue.data(),
                           response_prologue.size()) ||
                response_prologue != k_response_prologue)
            {
                state.native_response = 0;
                detail = "AdminCommand response function no longer matches the required prologue";
                return false;
            }

            size_t eligible{};
            size_t incompatible{};
            std::string incompatible_example;
            for (const auto& [verb, cdo] : state.verbs)
            {
                const auto executor = vtable_slot(cdo, state.executor_slot);
                const auto response = vtable_slot(cdo, state.response_slot);
                if (!function_is_executable(executor) || response != state.native_response)
                {
                    ++incompatible;
                    if (incompatible_example.empty())
                    {
                        incompatible_example = verb;
                    }
                    continue;
                }
                ++eligible;
            }
            if (!eligible)
            {
                detail = "AdminCommand registry has no commands matching the shared response method";
                if (!incompatible_example.empty())
                {
                    detail += "; incompatible=" + std::to_string(incompatible) +
                              " (example='" + incompatible_example + "')";
                }
                return false;
            }

            state.executor_detail = "shared response verified in " + std::to_string(eligible) + "/" +
                                    std::to_string(state.verbs.size()) + " command CDOs; executor slot=0x" +
                                    format_slot(state.executor_slot) + "; " + state.response_detail +
                                    "; incompatible=" + std::to_string(incompatible);
            if (!incompatible_example.empty())
            {
                state.executor_detail += " (example='" + incompatible_example + "')";
            }
            detail = state.executor_detail;
            return true;
        }

        auto controller_network_backed(NativeAdminExecutor::RuntimeState& state, UObject* controller) -> bool
        {
            // APlayerController retains the inherited Player reference. Some
            // SCUM builds also expose a NetConnection property directly, so
            // accept either live shape while still requiring a real engine
            // NetConnection object.
            for (const auto* property_name : {STR("Player"), STR("NetConnection")})
            {
                auto* connection = object_property(controller, property_name);
                if (live(connection) && connection->GetClassPrivate() &&
                    class_is_child_of(connection->GetClassPrivate(), state.net_connection_base))
                {
                    return true;
                }
            }
            return false;
        }

        auto find_controller(NativeAdminExecutor::RuntimeState& state,
                             std::string_view steam_id,
                             bool& network_backed,
                             std::string& detail) -> UObject*
        {
            std::vector<UObject*> controllers;
            RC::Unreal::UObjectGlobals::FindAllOf(STR("ConZPlayerController"), controllers);
            std::vector<UObject*> matching;
            for (auto* object : controllers)
            {
                if (!live(object) || !object->GetClassPrivate() ||
                    !class_is_child_of(object->GetClassPrivate(), state.controller_base))
                {
                    continue;
                }
                std::string candidate_id;
                if (get_user_id(object, state.get_user_id, candidate_id) && candidate_id == steam_id)
                {
                    matching.emplace_back(object);
                }
            }

            UObject* online{};
            size_t online_matches{};
            for (auto* candidate : matching)
            {
                if (controller_network_backed(state, candidate))
                {
                    online = candidate;
                    ++online_matches;
                }
            }
            if (online_matches == 1)
            {
                network_backed = true;
                detail = "target SteamID matched one online controller";
                return online;
            }
            if (online_matches > 1)
            {
                detail = "target SteamID matched multiple online controllers";
                return nullptr;
            }
            if (matching.size() == 1)
            {
                // The server-side AdminCommand executor only needs a real
                // controller Outer and live Prisoner. A just-disconnected or
                // restart-retained controller remains usable for location-based
                // commands, while the exact SteamID and live Pawn checks below
                // prevent guessing or selecting an unrelated player.
                network_backed = false;
                detail = "target SteamID matched one retained controller without an active network connection";
                return matching.front();
            }
            if (matching.size() > 1)
            {
                detail = "target SteamID matched multiple live controller objects";
                return nullptr;
            }
            detail = "target SteamID is not present in the live controller set";
            return nullptr;
        }

        auto call_native(uintptr_t function, UObject* instance, RC::Unreal::TArray<FString>* arguments,
                         bool& faulted) -> bool
        {
            using Execute = bool(__fastcall*)(UObject*, RC::Unreal::TArray<FString>*);
            const auto execute = reinterpret_cast<Execute>(function);
#if defined(_MSC_VER)
            __try
            {
                return execute(instance, arguments);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                faulted = true;
                return false;
            }
#else
            return execute(instance, arguments);
#endif
        }

        auto checked_flag(UObject* cdo, const wchar_t* name, bool& value) -> bool
        {
            auto* property = RC::Unreal::CastField<FBoolProperty>(cdo->GetPropertyByNameInChain(name));
            if (!property)
            {
                return false;
            }
            value = property->GetPropertyValueInContainer(cdo);
            return true;
        }
    }

    NativeAdminExecutor::Result NativeAdminExecutor::execute(std::string_view command)
    {
        std::vector<std::string> tokens;
        if (!tokenize(command, tokens))
        {
            return {false, false, "native command has an unterminated quoted argument"};
        }
        if (tokens.empty() || lowercase(tokens.front()) != "!exec")
        {
            return {};
        }

        Result result{true, false, {}};
        if (!m_enabled)
        {
            result.message = "native AdminCommand dispatcher is disabled";
            return result;
        }
        if (!m_unreal_ready || !m_state)
        {
            result.message = "native AdminCommand dispatcher is not ready";
            return result;
        }
        if (tokens.size() < 3 || tokens.size() > k_max_arguments + 3)
        {
            result.message = "usage: !exec <SteamID64> <command> [arguments]";
            return result;
        }
        if (!is_steam_id64(tokens[1]))
        {
            result.message = "execution context must be a 17-digit SteamID64";
            return result;
        }
        if (m_state->native_faulted)
        {
            result.message = "native execution is disabled after an exception; restart required";
            return result;
        }

        std::string detail;
        if (!resolve_runtime(*m_state, detail))
        {
            result.message = detail;
            return result;
        }
        if (!build_registry(*m_state, detail))
        {
            result.message = "native AdminCommand registry unavailable: " + detail;
            return result;
        }
        if (!m_native_executor_enabled)
        {
            result.message = "native AdminCommand executor is disabled by config";
            return result;
        }
        if (!resolve_executor(*m_state, detail))
        {
            result.message = "native AdminCommand executor unavailable: " + detail;
            return result;
        }

        const auto verb = normalize_verb(tokens[2]);
        const auto entry = m_state->verbs.find(verb);
        if (entry == m_state->verbs.end())
        {
            result.message = "command not found in SCUM AdminCommandRegistry: " + tokens[2];
            return result;
        }
        auto* cdo = entry->second;
        auto* command_class = cdo->GetClassPrivate();

        bool enabled{};
        bool shipping{};
        bool server{};
        auto* required_property = RC::Unreal::CastField<FIntProperty>(cdo->GetPropertyByNameInChain(STR("_numberOfRequiredArguments")));
        auto* repeating_property = RC::Unreal::CastField<FIntProperty>(cdo->GetPropertyByNameInChain(STR("_numberOfRepeatingArguments")));
        auto* arguments_property = RC::Unreal::CastField<FArrayProperty>(cdo->GetPropertyByNameInChain(STR("_argumentDescriptions")));
        if (!required_property || !repeating_property || !arguments_property || !arguments_property->GetInner() ||
            !checked_flag(cdo, STR("_isEnabled"), enabled) ||
            !checked_flag(cdo, STR("_isEnabledInShippingBuild"), shipping) ||
            !checked_flag(cdo, STR("_shouldExecuteOnServer"), server))
        {
            result.message = "SCUM AdminCommand metadata is incompatible for '" + tokens[2] + "'";
            return result;
        }
        const int required = required_property->GetPropertyValueInContainer(cdo);
        const int repeating = repeating_property->GetPropertyValueInContainer(cdo);
        FScriptArrayHelper descriptions(arguments_property, arguments_property->ContainerPtrToValuePtr<void>(cdo));
        const int declared = descriptions.Num();
        const int count = static_cast<int>(tokens.size() - 3);
        if (!enabled || !shipping || !server)
        {
            result.message = "SCUM AdminCommand is disabled or client-only: '" + tokens[2] + "'";
            return result;
        }
        if (required < 0 || declared < 0 || required > declared || declared > 64 || repeating < 0 || repeating > declared)
        {
            result.message = "SCUM AdminCommand argument metadata is incompatible for '" + tokens[2] + "'";
            return result;
        }
        if (count < required || (!repeating && count > declared) ||
            (repeating && count > declared && (count - declared) % repeating != 0))
        {
            result.message = "argument count mismatch for '" + tokens[2] + "': required=" + std::to_string(required) +
                             " declared=" + std::to_string(declared) + " repeating=" + std::to_string(repeating);
            return result;
        }

        bool network_backed{};
        const auto controller = find_controller(*m_state, tokens[1], network_backed, detail);
        if (!controller)
        {
            result.message = detail;
            return result;
        }
        auto* pawn = object_property(controller, STR("Pawn"));
        if (!live(pawn) || !pawn->GetClassPrivate() || !class_is_child_of(pawn->GetClassPrivate(), m_state->prisoner_class))
        {
            result.message = "target SteamID has no live Prisoner pawn";
            return result;
        }
        if (!implements_interface(controller, m_state->executor_interface))
        {
            result.message = "target controller does not implement SCUM AdminCommandExecutor";
            return result;
        }

        const auto executor = vtable_slot(cdo, m_state->executor_slot);
        if (!function_is_executable(executor) ||
            vtable_slot(cdo, m_state->response_slot) != m_state->native_response)
        {
            result.message = "SCUM AdminCommand '" + tokens[2] + "' does not match the verified executor contract";
            return result;
        }

        RC::Unreal::FStaticConstructObjectParameters construction{command_class, controller};
        auto* instance = RC::Unreal::UObjectGlobals::StaticConstructObject(construction);
        if (!live(instance) || instance->GetClassPrivate() != command_class || instance->GetOuterPrivate() != controller)
        {
            result.message = "could not construct AdminCommand with the real controller as Outer";
            return result;
        }
        if (vtable_slot(instance, m_state->executor_slot) != executor ||
            vtable_slot(instance, m_state->response_slot) != m_state->native_response)
        {
            result.message = "native AdminCommand instance vtable validation failed";
            return result;
        }

        RC::Unreal::TArray<FString> arguments{};
        for (size_t i = 3; i < tokens.size(); ++i)
        {
            std::wstring value;
            if (!widen_utf8(tokens[i], value))
            {
                result.message = "native command arguments must use valid UTF-8";
                return result;
            }
            arguments.Add(FString{value.c_str()});
        }
        bool faulted{};
        const bool executed = call_native(executor, instance, &arguments, faulted);
        if (faulted)
        {
            m_state->native_faulted = true;
            result.message = "SCUM AdminCommand raised a native exception; execution status is unknown and further native dispatch is disabled until restart";
            return result;
        }
        m_state->context_detail = "steam=" + tokens[1] + "; prisoner=live; slot=0x" +
                                  format_slot(m_state->executor_slot) +
                                  "; network=" + (network_backed ? "online" : "retained");
        m_state->context_network_backed = network_backed;
        if (!executed)
        {
            result.message = "SCUM AdminCommand returned false for '" + tokens[2] + "'";
            return result;
        }
        result.success = true;
        result.message = "ok: native AdminCommand '" + tokens[2] + "' executed for " + tokens[1];
        return result;
    }

    NativeAdminExecutor::Result NativeAdminExecutor::probe()
    {
        Result result{true, false, {}};
        if (!m_enabled)
        {
            result.message = "native AdminCommand dispatcher is disabled";
            return result;
        }
        if (!m_unreal_ready || !m_state)
        {
            result.message = "native AdminCommand dispatcher is not ready";
            return result;
        }
        std::string detail;
        if (!resolve_runtime(*m_state, detail))
        {
            result.message = detail;
            return result;
        }
        if (!build_registry(*m_state, detail))
        {
            result.message = "native AdminCommand registry unavailable: " + detail;
            return result;
        }
        if (!m_native_executor_enabled)
        {
            result.message = "native AdminCommand executor is disabled by config";
            return result;
        }
        if (!resolve_executor(*m_state, detail))
        {
            result.message = "native AdminCommand executor unavailable: " + detail;
            return result;
        }
        result.success = true;
        result.message = "ok: native AdminCommand dispatcher ready; " + status();
        return result;
    }

    std::string NativeAdminExecutor::status() const
    {
        std::ostringstream output;
        output << "native_dispatch=" << (m_enabled ? "enabled" : "disabled")
               << "; native_executor=" << (m_native_executor_enabled ? "enabled" : "disabled");
        if (!m_state)
        {
            return output.str();
        }
        output << "; verbs=" << m_state->verbs.size()
               << "; registry=" << m_state->registry_detail
               << "; executor=" << m_state->executor_detail
               << "; context=" << m_state->context_detail;
        if (m_state->native_faulted)
        {
            output << "; latched=faulted-until-restart";
        }
        return output.str();
    }
}
