#include <recomp_mod/archive.hpp>
#include "mod_runtime.h"
#include "rom_input.h"
#include "gba_high_resolution.h"
#include "codebreaker.h"
#include "mod_function_hooks.h"
#include "asset_picker.h"
#include "diagnostic_replay_setting.h"
#include "mod_diagnostics.h"

#include "../gba/crc32.h"
#include "../gba/foreign_presentation_internal.h"
#include "../gba/mod_audio.h"
#include "../gba/gba_ppu.h"
#include "../gba/sha1.h"

#if defined(GBARECOMP_MOD_UI)
#include "recomp_launcher.h"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

// Deliberately declared in this implementation file only.  This is the
// runtime-to-engine linkage used around a selected activation callback, not a
// mod API or an authorization mechanism that plugins can include.
namespace gbarecomp::mod_audio_engine_private {
void begin_stream_activation();
void end_stream_activation();
}  // namespace gbarecomp::mod_audio_engine_private

namespace fs = std::filesystem;

namespace gbarecomp {

bool mod_runtime_commit_impl(const fs::path& rom_path, bool allow_picker,
                             std::string* error);

namespace {

constexpr uint64_t kMaxArchiveBytes = 256ull * 1024ull * 1024ull;
constexpr uint32_t kMaxArchiveFiles = 4096;

enum class OptionType {
    Boolean,
    Choice,
    Integer,
};

struct Choice {
    std::string value;
    std::string label;
};

struct Option {
    std::string feature_id;
    std::string id;
    std::string label;
    std::string description;
    std::string group;
    OptionType type = OptionType::Boolean;
    std::string default_value = "false";
    int64_t min_value = 0;
    int64_t max_value = 1;
    int64_t step = 1;
    std::vector<Choice> choices;
};

struct Feature {
    std::string id;
    std::string name;
    std::string description;
    std::string group = "General";
    bool default_enabled = false;
    std::vector<std::string> plugins;
};

struct Target {
    std::string game_id;
    std::string rom_sha1;
};

// A package never contains this file. It describes a user-owned source file
// whose selected local path is retained only in mods/state.toml.
struct RequiredAsset {
    std::string feature_id;
    std::string id;
    std::string name;
    std::string sha1;
    uint64_t expected_size = 0;
    std::vector<std::string> extensions;
    std::string purpose;
};

// A declarative cheat: CodeBreaker Advance codes owned by one feature. The
// codes are parsed and range-checked when the manifest is read, so a package
// with a malformed or out-of-RAM code is rejected before anything can boot.
struct CheatRecord {
    std::string feature_id;
    std::string format;
    std::vector<std::string> codes;
    codebreaker::Program program;
};

struct Package {
    bool backup_save = false;
    uint32_t format_version = 0;
    std::string id;
    std::string version;
    std::string name;
    std::string author;
    std::string description;
    std::string license;
    fs::path root;
    std::vector<Target> targets;
    std::vector<Feature> features;
    std::vector<Option> options;
    std::vector<RequiredAsset> required_assets;
    std::vector<CheatRecord> cheats;
};

struct FeatureSelection {
    bool enabled = false;
    bool has_enabled = false;
    std::map<std::string, std::string> values;
};

struct PackageSelection {
    std::string version;
    std::map<std::string, FeatureSelection> features;
    // Package asset id -> absolute or user-selected local path. The source
    // bytes stay outside the package and are never copied by this runtime.
    std::map<std::string, std::string> asset_paths;
};

struct Diagnostic {
    std::string package_id;
    std::string feature_id;
    std::string related_package_id;
    std::string related_feature_id;
    std::string resource;
    std::string message;
};

struct ResolvedPlugin {
    std::string id;
    std::string package_id;
    std::string feature_id;
    GBAModActivationCallback callback = nullptr;
};

struct Validation {
    bool ok = true;
    std::vector<Diagnostic> diagnostics;
    std::vector<ResolvedPlugin> plugins;
};

struct RegisteredPlugin {
    GBAModActivationCallback activation = nullptr;
};

std::map<std::string, RegisteredPlugin>& registered_plugins() {
    static std::map<std::string, RegisteredPlugin> value;
    return value;
}

std::vector<GBAModActivationCallback>& reset_callbacks() {
    static std::vector<GBAModActivationCallback> value;
    return value;
}

struct Runtime {
    bool backup_requested = false;
    fs::path root;
    fs::path state_root;
    std::string game_id;
    std::string rom_sha1;
    std::map<std::string, std::map<std::string, Package>> packages;
    std::map<std::string, PackageSelection> selections;
    Validation validation;
    Validation committed;
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>>
        committed_options;
    std::map<std::string, std::map<std::string, std::string>>
        committed_asset_paths;
    // Programs of the enabled cheat features from the last successful commit,
    // in catalog order (package id, then manifest order).
    struct CommittedCheat {
        std::string package_id;
        std::string feature_id;
        codebreaker::Program program;  // copied: immune to a catalog rescan
    };
    std::vector<CommittedCheat> committed_cheats;
    std::string error;
    bool initialized = false;
    bool adaptive_view_enabled = false;
    int diagnostic_replay_enabled = -1;
    int internal_resolution = 0;
    int view_width = 0;
};

Runtime& state() {
    static Runtime value;
    return value;
}

void set_error(std::string* out, const std::string& value) {
    if (out) *out = value;
}

std::string trim(std::string value) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(),
                std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
                value.end());
    return value;
}

std::string strip_comment(const std::string& line) {
    bool quoted = false;
    bool escape = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (escape) {
            escape = false;
            continue;
        }
        if (quoted && c == '\\') {
            escape = true;
            continue;
        }
        if (c == '"') quoted = !quoted;
        if (c == '#' && !quoted) return line.substr(0, i);
    }
    return line;
}

bool parse_string(const std::string& text, std::string& out) {
    const std::string value = trim(text);
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        return false;
    out.clear();
    for (size_t i = 1; i + 1 < value.size(); ++i) {
        char c = value[i];
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++i + 1 >= value.size()) return false;
        switch (value[i]) {
            case '\\': out.push_back('\\'); break;
            case '"': out.push_back('"'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            default: return false;
        }
    }
    return true;
}

bool parse_bool(const std::string& text, bool& out) {
    const std::string value = trim(text);
    if (value == "true") {
        out = true;
        return true;
    }
    if (value == "false") {
        out = false;
        return true;
    }
    return false;
}

bool parse_string_array(const std::string& text,
                        std::vector<std::string>& out) {
    const std::string value = trim(text);
    if (value.size() < 2 || value.front() != '[' || value.back() != ']')
        return false;
    out.clear();
    std::string body = trim(value.substr(1, value.size() - 2));
    if (body.empty()) return true;
    while (!body.empty()) {
        bool quoted = false;
        bool escape = false;
        size_t comma = std::string::npos;
        for (size_t i = 0; i < body.size(); ++i) {
            const char c = body[i];
            if (escape) {
                escape = false;
                continue;
            }
            if (quoted && c == '\\') {
                escape = true;
                continue;
            }
            if (c == '"') quoted = !quoted;
            if (!quoted && c == ',') {
                comma = i;
                break;
            }
        }
        const std::string item = trim(body.substr(0, comma));
        std::string parsed;
        if (!parse_string(item, parsed)) return false;
        out.push_back(std::move(parsed));
        if (comma == std::string::npos) break;
        body = trim(body.substr(comma + 1));
        if (body.empty()) return false;
    }
    return true;
}

bool parse_int(const std::string& text, int64_t& out) {
    const std::string value = trim(text);
    if (value.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(value.c_str(), &end, 10);
    if (errno || !end || *end != '\0') return false;
    out = static_cast<int64_t>(parsed);
    return true;
}

bool valid_id(const std::string& value) {
    if (value.empty() || value.size() > 96 ||
        value.front() == '.' || value.back() == '.')
        return false;
    for (unsigned char c : value) {
        if (!(std::islower(c) || std::isdigit(c) ||
              c == '.' || c == '-' || c == '_'))
            return false;
    }
    return true;
}

bool valid_sha1(const std::string& value) {
    return value.size() == 40 &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return std::isdigit(c) || (c >= 'a' && c <= 'f');
        });
}

bool valid_extension(const std::string& value) {
    return !value.empty() && value.size() <= 16 &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return std::isalnum(c);
        });
}

const Feature* find_feature(const Package& package,
                            const std::string& feature_id) {
    const auto it = std::find_if(
        package.features.begin(), package.features.end(),
        [&](const Feature& feature) { return feature.id == feature_id; });
    return it == package.features.end() ? nullptr : &*it;
}

const Option* find_option(const Package& package,
                          const std::string& feature_id,
                          const std::string& option_id) {
    const auto it = std::find_if(
        package.options.begin(), package.options.end(),
        [&](const Option& option) {
            return option.feature_id == feature_id && option.id == option_id;
        });
    return it == package.options.end() ? nullptr : &*it;
}

bool validate_option_value(const Option& option, const std::string& value,
                           std::string* error) {
    if (option.type == OptionType::Boolean) {
        if (value == "true" || value == "false") return true;
        set_error(error, option.label + " must be true or false");
        return false;
    }
    if (option.type == OptionType::Choice) {
        const bool found = std::any_of(
            option.choices.begin(), option.choices.end(),
            [&](const Choice& choice) { return choice.value == value; });
        if (found) return true;
        set_error(error, option.label + " has an unknown choice");
        return false;
    }
    int64_t parsed = 0;
    if (!parse_int(value, parsed) ||
        parsed < option.min_value || parsed > option.max_value ||
        option.step <= 0 ||
        (parsed - option.min_value) % option.step != 0) {
        set_error(error, option.label + " is outside its allowed range");
        return false;
    }
    return true;
}

bool read_manifest(const fs::path& path, Package& out, std::string* error) {
    std::ifstream file(path);
    if (!file) {
        set_error(error, "cannot open manifest: " + path.string());
        return false;
    }

    enum class Section {
        Package,
        Target,
        Feature,
        Option,
        Choice,
        Plugin,
        Asset,
        Cheat,
    };
    Section section = Section::Package;
    Target* target = nullptr;
    Feature* feature = nullptr;
    Option* option = nullptr;
    Choice* choice = nullptr;
    RequiredAsset* asset = nullptr;
    CheatRecord* cheat = nullptr;
    std::string plugin_feature;
    std::string plugin_id;

    auto finish_plugin = [&]() -> bool {
        if (plugin_feature.empty() && plugin_id.empty()) return true;
        Feature* owner = nullptr;
        for (Feature& candidate : out.features) {
            if (candidate.id == plugin_feature) {
                owner = &candidate;
                break;
            }
        }
        if (!owner || !valid_id(plugin_id)) {
            set_error(error, "plugin has an invalid feature or id");
            return false;
        }
        owner->plugins.push_back(plugin_id);
        plugin_feature.clear();
        plugin_id.clear();
        return true;
    };

    std::string raw;
    size_t line_number = 0;
    while (std::getline(file, raw)) {
        ++line_number;
        std::string line = trim(strip_comment(raw));
        if (line.empty()) continue;
        if (line.rfind("[[", 0) == 0 &&
            line.size() >= 4 &&
            line.substr(line.size() - 2) == "]]") {
            if (section == Section::Plugin && !finish_plugin()) return false;
            const std::string name = trim(line.substr(2, line.size() - 4));
            target = nullptr;
            feature = nullptr;
            option = nullptr;
            choice = nullptr;
            asset = nullptr;
            cheat = nullptr;
            if (name == "target") {
                section = Section::Target;
                out.targets.emplace_back();
                target = &out.targets.back();
            } else if (name == "feature") {
                section = Section::Feature;
                out.features.emplace_back();
                feature = &out.features.back();
            } else if (name == "option") {
                section = Section::Option;
                out.options.emplace_back();
                option = &out.options.back();
            } else if (name == "option.choice") {
                if (out.options.empty()) {
                    set_error(error, "option.choice appears before option");
                    return false;
                }
                section = Section::Choice;
                out.options.back().choices.emplace_back();
                option = &out.options.back();
                choice = &option->choices.back();
            } else if (name == "plugin") {
                section = Section::Plugin;
            } else if (name == "asset") {
                section = Section::Asset;
                out.required_assets.emplace_back();
                asset = &out.required_assets.back();
            } else if (name == "cheat") {
                section = Section::Cheat;
                out.cheats.emplace_back();
                cheat = &out.cheats.back();
            } else {
                set_error(error, "unsupported manifest section [[" + name + "]]");
                return false;
            }
            continue;
        }

        const size_t equals = line.find('=');
        if (equals == std::string::npos) {
            set_error(error, "invalid manifest line " +
                             std::to_string(line_number));
            return false;
        }
        const std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));
        std::string string_value;
        int64_t int_value = 0;
        bool bool_value = false;

        auto string_field = [&](std::string& field) -> bool {
            if (!parse_string(value, string_value)) return false;
            field = string_value;
            return true;
        };

        bool known = true;
        bool parsed = true;
        switch (section) {
            case Section::Package:
                if (key == "format_version") {
                    parsed = parse_int(value, int_value) &&
                             int_value >= 1 && int_value <= 1;
                    if (parsed) out.format_version = (uint32_t)int_value;
                } else if (key == "id") parsed = string_field(out.id);
                else if (key == "version") parsed = string_field(out.version);
                else if (key == "name") parsed = string_field(out.name);
                else if (key == "author") parsed = string_field(out.author);
                else if (key == "description") parsed = string_field(out.description);
                else if (key == "license") parsed = string_field(out.license);
                else if (key == "resolver") {
                    parsed = parse_string(value, string_value) &&
                             string_value == "declarative";
                } else if (key == "save_compatibility") {
                    parsed = parse_string(value, string_value);
                    out.backup_save = string_value == "backup";
                } else known = false;
                break;
            case Section::Target:
                if (!target) parsed = false;
                else if (key == "game_id") parsed = string_field(target->game_id);
                else if (key == "rom_sha1") parsed = string_field(target->rom_sha1);
                else known = false;
                break;
            case Section::Feature:
                feature = out.features.empty() ? nullptr : &out.features.back();
                if (!feature) parsed = false;
                else if (key == "id") parsed = string_field(feature->id);
                else if (key == "name") parsed = string_field(feature->name);
                else if (key == "description") parsed = string_field(feature->description);
                else if (key == "group") parsed = string_field(feature->group);
                else if (key == "default_enabled") {
                    parsed = parse_bool(value, bool_value);
                    if (parsed) feature->default_enabled = bool_value;
                } else known = false;
                break;
            case Section::Option:
                option = out.options.empty() ? nullptr : &out.options.back();
                if (!option) parsed = false;
                else if (key == "feature") parsed = string_field(option->feature_id);
                else if (key == "id") parsed = string_field(option->id);
                else if (key == "label") parsed = string_field(option->label);
                else if (key == "description") parsed = string_field(option->description);
                else if (key == "group") parsed = string_field(option->group);
                else if (key == "type") {
                    parsed = parse_string(value, string_value);
                    if (parsed && string_value == "boolean")
                        option->type = OptionType::Boolean;
                    else if (parsed && string_value == "choice")
                        option->type = OptionType::Choice;
                    else if (parsed && string_value == "integer")
                        option->type = OptionType::Integer;
                    else parsed = false;
                } else if (key == "default") {
                    if (parse_string(value, string_value))
                        option->default_value = string_value;
                    else if (parse_bool(value, bool_value))
                        option->default_value = bool_value ? "true" : "false";
                    else if (parse_int(value, int_value))
                        option->default_value = std::to_string(int_value);
                    else parsed = false;
                } else if (key == "min") {
                    parsed = parse_int(value, option->min_value);
                } else if (key == "max") {
                    parsed = parse_int(value, option->max_value);
                } else if (key == "step") {
                    parsed = parse_int(value, option->step);
                } else known = false;
                break;
            case Section::Choice:
                option = out.options.empty() ? nullptr : &out.options.back();
                choice = (!option || option->choices.empty())
                    ? nullptr : &option->choices.back();
                if (!choice) parsed = false;
                else if (key == "value") parsed = string_field(choice->value);
                else if (key == "label") parsed = string_field(choice->label);
                else known = false;
                break;
            case Section::Plugin:
                if (key == "feature") parsed = string_field(plugin_feature);
                else if (key == "id") parsed = string_field(plugin_id);
                else known = false;
                break;
            case Section::Asset:
                asset = out.required_assets.empty()
                    ? nullptr : &out.required_assets.back();
                if (!asset) parsed = false;
                else if (key == "feature") parsed = string_field(asset->feature_id);
                else if (key == "id") parsed = string_field(asset->id);
                else if (key == "name") parsed = string_field(asset->name);
                else if (key == "sha1") parsed = string_field(asset->sha1);
                else if (key == "size") {
                    parsed = parse_int(value, int_value) && int_value > 0;
                    if (parsed)
                        asset->expected_size = static_cast<uint64_t>(int_value);
                } else if (key == "extensions") {
                    parsed = parse_string_array(value, asset->extensions);
                } else if (key == "purpose") {
                    parsed = string_field(asset->purpose);
                } else known = false;
                break;
            case Section::Cheat:
                cheat = out.cheats.empty() ? nullptr : &out.cheats.back();
                if (!cheat) parsed = false;
                else if (key == "feature") parsed = string_field(cheat->feature_id);
                else if (key == "format") parsed = string_field(cheat->format);
                else if (key == "codes")
                    parsed = parse_string_array(value, cheat->codes);
                else known = false;
                break;
        }
        if (!known || !parsed) {
            set_error(error, "invalid or unsupported manifest field '" + key +
                             "' on line " + std::to_string(line_number));
            return false;
        }
    }
    if (section == Section::Plugin && !finish_plugin()) return false;

    if (out.format_version != 1 || !valid_id(out.id) ||
        out.version.empty() || out.name.empty() || out.targets.empty() ||
        out.features.empty()) {
        set_error(error, "manifest is missing required package fields");
        return false;
    }
    std::set<std::string> feature_ids;
    for (const Target& item : out.targets) {
        if (item.game_id.empty() || !valid_sha1(item.rom_sha1)) {
            set_error(error, "manifest has an invalid target");
            return false;
        }
    }
    for (const Feature& item : out.features) {
        if (!valid_id(item.id) || item.name.empty() ||
            !feature_ids.insert(item.id).second) {
            set_error(error, "manifest has an invalid or duplicate feature");
            return false;
        }
    }
    std::set<std::pair<std::string, std::string>> option_ids;
    for (const Option& item : out.options) {
        if (!find_feature(out, item.feature_id) || !valid_id(item.id) ||
            item.label.empty() ||
            !option_ids.insert({item.feature_id, item.id}).second ||
            !validate_option_value(item, item.default_value, error)) {
            if (error && error->empty())
                *error = "manifest has an invalid option";
            return false;
        }
        if (item.type == OptionType::Choice &&
            (item.choices.empty() ||
             std::any_of(item.choices.begin(), item.choices.end(),
                         [](const Choice& c) {
                             return c.value.empty() || c.label.empty();
                         }))) {
            set_error(error, "choice option has no valid choices");
            return false;
        }
    }
    std::set<std::string> asset_ids;
    for (const RequiredAsset& item : out.required_assets) {
        if (!find_feature(out, item.feature_id) || !valid_id(item.id) ||
            item.name.empty() ||
            !valid_sha1(item.sha1) || item.expected_size == 0 ||
            item.expected_size > std::numeric_limits<size_t>::max() ||
            item.extensions.empty() || item.purpose.empty() ||
            !asset_ids.insert(item.id).second ||
            std::any_of(item.extensions.begin(), item.extensions.end(),
                        [](const std::string& extension) {
                            return !valid_extension(extension);
                        })) {
            set_error(error, "manifest has an invalid or duplicate required asset");
            return false;
        }
    }
    for (CheatRecord& item : out.cheats) {
        const Feature* owner = find_feature(out, item.feature_id);
        if (!owner || item.format != "codebreaker") {
            set_error(error, "cheat has an unknown feature or unsupported format");
            return false;
        }
        // Cheats change simulation state, so they are never on unless the
        // player enables them: off must stay byte-identical to stock.
        if (owner->default_enabled) {
            set_error(error, "cheat feature '" + owner->id +
                             "' must have default_enabled = false");
            return false;
        }
        std::string code_error;
        if (!codebreaker::parse(item.codes, &item.program, &code_error)) {
            set_error(error, "cheat feature '" + owner->id + "': " + code_error);
            return false;
        }
    }
    return true;
}

const Package* selected_package(const Runtime& runtime,
                                const std::string& id) {
    const auto packages = runtime.packages.find(id);
    if (packages == runtime.packages.end() || packages->second.empty())
        return nullptr;
    const auto selection = runtime.selections.find(id);
    if (selection != runtime.selections.end() &&
        !selection->second.version.empty()) {
        const auto version =
            packages->second.find(selection->second.version);
        if (version != packages->second.end()) return &version->second;
    }
    return &packages->second.rbegin()->second;
}

PackageSelection& package_selection(Runtime& runtime,
                                    const Package& package) {
    PackageSelection& selection = runtime.selections[package.id];
    if (selection.version.empty()) selection.version = package.version;
    return selection;
}

bool feature_enabled(Runtime& runtime, const Package& package,
                     const Feature& feature) {
    PackageSelection& package_state = package_selection(runtime, package);
    FeatureSelection& selection = package_state.features[feature.id];
    return selection.has_enabled ? selection.enabled :
                                   feature.default_enabled;
}

std::string option_value(Runtime& runtime, const Package& package,
                         const Feature& feature, const Option& option) {
    PackageSelection& package_state = package_selection(runtime, package);
    FeatureSelection& selection = package_state.features[feature.id];
    const auto value = selection.values.find(option.id);
    return value == selection.values.end() ? option.default_value :
                                             value->second;
}

bool target_matches(const Package& package, const Runtime& runtime) {
    return std::any_of(
        package.targets.begin(), package.targets.end(),
        [&](const Target& target) {
            return target.game_id == runtime.game_id &&
                   target.rom_sha1 == runtime.rom_sha1;
        });
}

struct RequiredAssetPickerSpec {
    std::string display_name;
    std::string dialog_filter;
    std::string dialog_title;
    AssetSpec spec;
};

RequiredAssetPickerSpec required_asset_spec(const RequiredAsset& asset) {
    RequiredAssetPickerSpec result;
    result.display_name = asset.name;
    std::ostringstream patterns;
    for (size_t i = 0; i < asset.extensions.size(); ++i) {
        if (i) patterns << ';';
        patterns << "*." << asset.extensions[i] << ";*.";
        for (char c : asset.extensions[i])
            patterns << static_cast<char>(std::toupper(
                static_cast<unsigned char>(c)));
    }
    // OPENFILENAME requires a double-NUL terminated pair list. The picker
    // copies this synchronously, so these strings remain valid for the call.
    result.dialog_filter = asset.name + " (" + patterns.str() + ")";
    result.dialog_filter.push_back('\0');
    result.dialog_filter += patterns.str();
    constexpr char all_files[] = "\0All Files (*.*)\0*.*\0";
    result.dialog_filter.append(all_files, sizeof(all_files) - 1);
    result.dialog_title = "Select " + asset.name;
    result.spec.cache_filename = "";
    result.spec.expected_size = static_cast<size_t>(asset.expected_size);
    result.spec.expected_sha1 = asset.sha1.c_str();
    result.spec.hash_mismatch_is_error = true;
    result.spec.persist_cache = false;
    return result;
}

void bind_required_asset_spec(RequiredAssetPickerSpec* value) {
    value->spec.display_name = value->display_name.c_str();
    value->spec.dialog_filter = value->dialog_filter.c_str();
    value->spec.dialog_title = value->dialog_title.c_str();
}

void validate_required_assets(Runtime& runtime, const Package& package,
                              Validation* result) {
    if (!target_matches(package, runtime)) return;
    const PackageSelection& selection = package_selection(runtime, package);
    for (const RequiredAsset& asset : package.required_assets) {
        const Feature* owner = find_feature(package, asset.feature_id);
        if (!owner || !feature_enabled(runtime, package, *owner)) continue;
        const auto path = selection.asset_paths.find(asset.id);
        if (path == selection.asset_paths.end() || path->second.empty()) {
            result->ok = false;
            result->diagnostics.push_back({
                package.id, owner->id, {}, {}, "asset:" + asset.id,
                "Required asset '" + asset.name + "' has not been selected. " +
                    asset.purpose
            });
            continue;
        }
        RequiredAssetPickerSpec spec = required_asset_spec(asset);
        bind_required_asset_spec(&spec);
        const AssetResult checked = validate_asset_path(path->second, spec.spec);
        if (!checked.ok) {
            result->ok = false;
            result->diagnostics.push_back({
                package.id, owner->id, {}, {}, "asset:" + asset.id,
                "Required asset '" + asset.name + "' is unavailable or invalid: " +
                    checked.error
            });
        }
    }
}

Validation validate(Runtime& runtime) {
    Validation result;
    std::map<std::string, ResolvedPlugin> claimed;
    for (const auto& [id, versions] : runtime.packages) {
        (void)versions;
        const Package* package = selected_package(runtime, id);
        if (!package) continue;
        for (const Feature& feature : package->features) {
            if (!feature_enabled(runtime, *package, feature)) continue;
            if (!target_matches(*package, runtime)) {
                result.ok = false;
                result.diagnostics.push_back({
                    package->id, feature.id, {}, {},
                    "target:" + runtime.game_id,
                    "This feature does not support the selected stock ROM."
                });
                continue;
            }
            for (const std::string& plugin_id : feature.plugins) {
                const auto registered = registered_plugins().find(plugin_id);
                if (registered == registered_plugins().end() ||
                    !registered->second.activation) {
                    result.ok = false;
                    result.diagnostics.push_back({
                        package->id, feature.id, {}, {},
                        "plugin:" + plugin_id,
                        "The executable does not provide this trusted plugin."
                    });
                    continue;
                }
                ResolvedPlugin candidate{
                    plugin_id, package->id, feature.id,
                    registered->second.activation
                };
                const auto prior = claimed.find(plugin_id);
                if (prior != claimed.end()) {
                    result.ok = false;
                    result.diagnostics.push_back({
                        package->id, feature.id,
                        prior->second.package_id, prior->second.feature_id,
                        "plugin:" + plugin_id,
                        "Two enabled features claim the same trusted plugin."
                    });
                    result.diagnostics.push_back({
                        prior->second.package_id, prior->second.feature_id,
                        package->id, feature.id,
                        "plugin:" + plugin_id,
                        "Two enabled features claim the same trusted plugin."
                    });
                    continue;
                }
                claimed.emplace(plugin_id, candidate);
            }
        }
    }
    for (const auto& [id, plugin] : claimed) {
        (void)id;
        result.plugins.push_back(plugin);
    }
    for (const auto& [id, versions] : runtime.packages) {
        (void)versions;
        const Package* package = selected_package(runtime, id);
        if (package) validate_required_assets(runtime, *package, &result);
    }
    return result;
}

bool scan(Runtime& runtime, std::string* error) {
    runtime.packages.clear();
    const fs::path packages_root = runtime.root / "packages";
    std::error_code ec;
    fs::create_directories(packages_root, ec);
    if (ec) {
        set_error(error, "cannot create mods directory: " + ec.message());
        return false;
    }
    for (const fs::directory_entry& package_dir :
         fs::directory_iterator(packages_root, ec)) {
        if (ec) break;
        if (!package_dir.is_directory()) continue;
        for (const fs::directory_entry& version_dir :
             fs::directory_iterator(package_dir.path(), ec)) {
            if (ec) break;
            if (!version_dir.is_directory()) continue;
            const fs::path manifest = version_dir.path() / "manifest.toml";
            if (!fs::is_regular_file(manifest)) continue;
            Package package;
            if (!read_manifest(manifest, package, error)) return false;
            if (package.id != package_dir.path().filename().string() ||
                package.version != version_dir.path().filename().string()) {
                set_error(error, "package directory does not match manifest: " +
                                 manifest.string());
                return false;
            }
            package.root = version_dir.path();
            runtime.packages[package.id][package.version] = std::move(package);
        }
        if (ec) break;
    }
    if (ec) {
        set_error(error, "cannot scan mods directory: " + ec.message());
        return false;
    }
    return true;
}

bool load_state(Runtime& runtime, std::string* error) {
    runtime.selections.clear();
    const fs::path path = runtime.state_root / "state.toml";
    if (!fs::exists(path)) return true;
    std::ifstream file(path);
    if (!file) {
        set_error(error, "cannot read mod state");
        return false;
    }
    enum class Section { Root, Package, Feature, Values, Asset };
    Section section = Section::Root;
    std::string current_package;
    std::string current_feature;
    std::string raw;
    while (std::getline(file, raw)) {
        const std::string line = trim(strip_comment(raw));
        if (line.empty()) continue;
        if (line == "[[package]]") {
            section = Section::Package;
            current_package.clear();
            current_feature.clear();
            continue;
        }
        if (line == "[[feature]]") {
            section = Section::Feature;
            current_package.clear();
            current_feature.clear();
            continue;
        }
        if (line == "[feature.values]") {
            section = Section::Values;
            continue;
        }
        if (line == "[[asset]]") {
            section = Section::Asset;
            current_package.clear();
            current_feature.clear();
            continue;
        }
        const size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));
        std::string parsed;
        bool enabled = false;
        if (section == Section::Root) continue;
        if (section == Section::Package) {
            if (key == "id" && parse_string(value, current_package)) {
                runtime.selections[current_package];
            } else if (key == "version" && !current_package.empty() &&
                       parse_string(value, parsed)) {
                runtime.selections[current_package].version = parsed;
            }
            continue;
        }
        if (section == Section::Feature) {
            if (key == "package_id" && parse_string(value, current_package)) {
                runtime.selections[current_package];
            } else if (key == "id" && parse_string(value, current_feature)) {
                if (!current_package.empty())
                    runtime.selections[current_package].features[current_feature];
            } else if (key == "enabled" && !current_package.empty() &&
                       !current_feature.empty() &&
                       parse_bool(value, enabled)) {
                FeatureSelection& selection =
                    runtime.selections[current_package].features[current_feature];
                selection.enabled = enabled;
                selection.has_enabled = true;
            }
            continue;
        }
        if (section == Section::Values && !current_package.empty() &&
            !current_feature.empty() && parse_string(value, parsed)) {
            runtime.selections[current_package]
                .features[current_feature].values[key] = parsed;
        }
        if (section == Section::Asset) {
            if (key == "package_id" && parse_string(value, current_package)) {
                runtime.selections[current_package];
            } else if (key == "id" && !current_package.empty() &&
                       parse_string(value, current_feature)) {
                runtime.selections[current_package].asset_paths[current_feature];
            } else if (key == "path" && !current_package.empty() &&
                       !current_feature.empty() && parse_string(value, parsed)) {
                runtime.selections[current_package].asset_paths[current_feature] = parsed;
            }
        }
    }
    return true;
}

std::string quote_toml(const std::string& value) {
    std::string out = "\"";
    for (char c : value) {
        if (c == '\\' || c == '"') out.push_back('\\');
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool save_state(Runtime& runtime, std::string* error) {
    std::error_code ec;
    fs::create_directories(runtime.state_root, ec);
    // Unique temp per process: concurrent launches (parallel harnesses,
    // multiple instances) publish the same derived state. A shared temp name
    // let one process's rename consume another's file (ENOENT), whose retry
    // then removed the freshly published output.
#ifdef _WIN32
    const auto publish_pid =
        static_cast<unsigned long long>(GetCurrentProcessId());
#else
    const auto publish_pid = static_cast<unsigned long long>(::getpid());
#endif
    const fs::path temp =
        runtime.state_root / ("state.toml." + std::to_string(publish_pid) + ".tmp");
    const fs::path output = runtime.state_root / "state.toml";
    std::ofstream file(temp, std::ios::trunc);
    if (!file) {
        set_error(error, "cannot write mod state");
        return false;
    }
    file << "format_version = 1\n";
    for (const auto& [package_id, selection] : runtime.selections) {
        file << "\n[[package]]\nid = " << quote_toml(package_id)
             << "\nversion = " << quote_toml(selection.version) << "\n";
    }
    for (const auto& [package_id, selection] : runtime.selections) {
        for (const auto& [feature_id, feature] : selection.features) {
            file << "\n[[feature]]\npackage_id = " << quote_toml(package_id)
                 << "\nid = " << quote_toml(feature_id) << "\n";
            // An inherited value is not an explicit player choice. Retain
            // that distinction when options or catalog queries create a row.
            if (feature.has_enabled)
                file << "enabled = " << (feature.enabled ? "true" : "false") << "\n";
            if (!feature.values.empty()) {
                file << "\n[feature.values]\n";
                for (const auto& [key, value] : feature.values)
                    file << key << " = " << quote_toml(value) << "\n";
            }
        }
    }
    for (const auto& [package_id, selection] : runtime.selections) {
        for (const auto& [asset_id, path] : selection.asset_paths) {
            if (path.empty()) continue;
            file << "\n[[asset]]\npackage_id = " << quote_toml(package_id)
                 << "\nid = " << quote_toml(asset_id)
                 << "\npath = " << quote_toml(path) << "\n";
        }
    }
    file.close();
    if (!file) {
        set_error(error, "cannot finish writing mod state");
        return false;
    }
    fs::rename(temp, output, ec);
    if (ec) {
        fs::remove(output, ec);
        ec.clear();
        fs::rename(temp, output, ec);
    }
    if (ec) {
        set_error(error, "cannot publish mod state: " + ec.message());
        return false;
    }
    return true;
}

const Package* diagnostic_replay_package(Runtime& runtime) {
    const Package* package = selected_package(runtime, kDiagnosticReplayPackage);
    return package && target_matches(*package, runtime) &&
        find_feature(*package, kDiagnosticReplayFeature) ? package : nullptr;
}

std::optional<bool> legacy_diagnostic_replay_selection(const Runtime& runtime) {
    const auto package = runtime.selections.find("gba.diagnostics");
    if (package == runtime.selections.end()) return std::nullopt;
    const auto feature = package->second.features.find("recording");
    if (feature == package->second.features.end() || !feature->second.has_enabled)
        return std::nullopt;
    return feature->second.enabled;
}

bool import_legacy_diagnostic_replay(Runtime& runtime, std::string* error) {
    const Package* package = diagnostic_replay_package(runtime);
    if (!package) return true;
    auto& selection = package_selection(runtime, *package)
        .features[kDiagnosticReplayFeature];
    if (selection.has_enabled) return true;
    // An explicit package choice takes precedence over the older config fallback.
    auto legacy = legacy_diagnostic_replay_selection(runtime);
    if (!legacy.has_value())
        legacy = diagnostic_replay_saved_setting(
            (runtime.state_root.parent_path() / "config.ini").string());
    if (!legacy.has_value()) return true;
    selection.enabled = *legacy;
    selection.has_enabled = true;
    return save_state(runtime, error);
}

bool read_file(const fs::path& path, std::vector<uint8_t>& out,
               std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        set_error(error, "cannot open " + path.string());
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || (uint64_t)size > kMaxArchiveBytes) {
        set_error(error, "archive is too large");
        return false;
    }
    in.seekg(0);
    out.resize((size_t)size);
    if (!out.empty() && !in.read((char*)out.data(), size)) {
        set_error(error, "cannot read " + path.string());
        return false;
    }
    return true;
}

constexpr const char* kAssetWorkspaceOwner = ".gbarecomp-asset-owner-v1";

uint64_t asset_workspace_pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<uint64_t>(getpid());
#endif
}

bool asset_workspace_process_dead(uint64_t pid) {
    if (!pid || pid > 0x7fffffffu) return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return exited;
#else
    return kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
#endif
}

bool asset_workspace_link(const fs::path& path) {
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(path, ec)) || ec) return true;
#ifdef _WIN32
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
#endif
    return false;
}

bool asset_workspace_member(const std::string& name) try {
    if (name.empty() || name.size() > 1024 || name.find('\\') != std::string::npos ||
        name.find(':') != std::string::npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; })) return false;
    const auto path = fs::u8path(name);
    if (path.has_root_path() || path == kAssetWorkspaceOwner) return false;
    for (const auto& part : path)
        if (part == "." || part == ".." || part == ".git" || part.empty()) return false;
    return true;
} catch (const std::exception&) {
    return false;
}

// The marker registers the only file this exclusive workspace may receive.
// A partial extraction is still ours; extra files or links revoke cleanup.
bool remove_asset_workspace(const fs::path& root, const fs::path& path, bool current_process) try {
    std::error_code ec;
    const auto canonical_root = fs::weakly_canonical(root, ec);
    if (ec || asset_workspace_link(path) || !fs::is_directory(path, ec) || ec) return false;
    if (fs::weakly_canonical(path.parent_path(), ec) != canonical_root || ec) return false;
    const auto owner = path / kAssetWorkspaceOwner;
    if (asset_workspace_link(owner) || !fs::is_regular_file(owner, ec) || ec ||
        fs::file_size(owner, ec) > 4096 || ec || fs::hard_link_count(owner, ec) != 1 || ec) return false;
    std::string magic, member;
    uint64_t pid = 0, maximum = 0;
    {
        std::ifstream marker(owner, std::ios::binary);
        if (!(marker >> magic >> pid >> maximum >> std::quoted(member)) ||
            magic != "gbarecomp-asset-read-v1" || !maximum || maximum > 32u * 1024u * 1024u ||
            !asset_workspace_member(member)) return false;
        marker >> std::ws;
        if (!marker.eof()) return false;
    }
    const auto prefix = ".asset-read-v1-" + std::to_string(pid) + "-";
    if (path.filename().native().rfind(fs::path(prefix).native(), 0) != 0 ||
        (current_process ? pid != asset_workspace_pid() : !asset_workspace_process_dead(pid))) return false;
    const auto input = path / fs::u8path(member);
    std::set<fs::path> parents;
    for (auto parent = input.parent_path(); parent != path; parent = parent.parent_path()) parents.insert(parent);
    std::vector<fs::path> directories;
    bool has_input = false;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        const auto item = it->path();
        if (asset_workspace_link(item)) return false;
        const auto status = it->symlink_status(ec);
        if (ec) return false;
        if (fs::is_directory(status) && parents.count(item)) directories.push_back(item);
        else if (fs::is_regular_file(status) && item == owner) continue;
        else if (fs::is_regular_file(status) && item == input &&
                 fs::file_size(item, ec) <= maximum && !ec && fs::hard_link_count(item, ec) == 1 && !ec)
            has_input = true;
        else return false; // Unknown files, nested repositories and special files survive.
    }
    if (ec) return false;
    if (has_input && (!fs::remove(input, ec) || ec)) return false;
    std::sort(directories.begin(), directories.end(), [](const auto& a, const auto& b) {
        return a.native().size() > b.native().size();
    });
    for (const auto& directory : directories)
        if (!fs::remove(directory, ec) || ec) return false;
    if (!fs::remove(owner, ec) || ec) return false;
    return fs::remove(path, ec) && !ec;
} catch (const std::exception&) {
    return false; // A malformed or unreadable marker never authorizes deletion.
}

void clean_stale_asset_workspaces(const fs::path& root) {
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        // Legacy unmarked directories have no ownership proof and stay intact.
        if (it->path().filename().native().rfind(fs::path(".asset-read-v1-").native(), 0) == 0)
            remove_asset_workspace(root, it->path(), false);
    }
}

using ZipEntry = recomp::mods::ZipEntry;
using recomp::mods::parse_zip;
using recomp::mods::extract_zip;

bool install_archive(Runtime& runtime, const fs::path& archive,
                     std::string* installed_id,
                     std::string* installed_version,
                     std::string* error) {
    if (archive.extension() != ".gbamod") {
        set_error(error, "GBA mod archives must use the .gbamod extension");
        return false;
    }
    std::vector<uint8_t> bytes;
    std::vector<ZipEntry> entries;
    if (!read_file(archive, bytes, error) ||
        !parse_zip(bytes, entries, error))
        return false;
    const bool has_manifest = std::any_of(
        entries.begin(), entries.end(),
        [](const ZipEntry& entry) {
            return entry.name == "manifest.toml" && !entry.directory;
        });
    if (!has_manifest) {
        set_error(error, "archive has no root manifest.toml");
        return false;
    }
    const uint64_t nonce = (uint64_t)
        std::chrono::high_resolution_clock::now().time_since_epoch().count();
    const fs::path staging =
        runtime.root / (".staging-" + std::to_string(nonce));
    std::error_code ec;
    auto cleanup = [&]() {
        std::error_code ignored;
        fs::remove_all(staging, ignored);
    };
    if (!extract_zip(bytes, entries, staging, error)) {
        cleanup();
        return false;
    }
    Package package;
    if (!read_manifest(staging / "manifest.toml", package, error)) {
        cleanup();
        return false;
    }
    const fs::path destination =
        runtime.root / "packages" / package.id / package.version;
    if (fs::exists(destination)) {
        cleanup();
        set_error(error, package.id + " " + package.version +
                         " is already installed");
        return false;
    }
    fs::create_directories(destination.parent_path(), ec);
    if (!ec) fs::rename(staging, destination, ec);
    if (ec) {
        cleanup();
        set_error(error, "cannot publish installed package: " + ec.message());
        return false;
    }
    if (installed_id) *installed_id = package.id;
    if (installed_version) *installed_version = package.version;
    return true;
}

bool sha1_file(const fs::path& path, std::string& out,
               std::string* error) {
    std::vector<uint8_t> bytes;
    if (!read_file(path, bytes, error)) return false;
    out = gba::sha1(bytes.data(), bytes.size()).hex();
    return true;
}

#if defined(GBARECOMP_MOD_UI)
template <size_t N>
void copy_text(char (&out)[N], const std::string& value) {
    std::snprintf(out, N, "%s", value.c_str());
}

std::vector<const Package*> selected_packages(Runtime& runtime) {
    std::vector<const Package*> result;
    for (const auto& [id, versions] : runtime.packages) {
        (void)versions;
        const Package* package = selected_package(runtime, id);
        if (package) result.push_back(package);
    }
    return result;
}

struct FeatureRef {
    const Package* package = nullptr;
    const Feature* feature = nullptr;
};

std::vector<FeatureRef> selected_features(Runtime& runtime) {
    std::vector<FeatureRef> result;
    for (const Package* package : selected_packages(runtime))
        for (const Feature& feature : package->features)
            result.push_back({package, &feature});
    return result;
}

void refresh_validation() {
    state().validation = validate(state());
}

int provider_package_count(void*) {
    return (int)selected_packages(state()).size();
}

int provider_package_get(void*, int index,
                         RecompLauncherCModPackage* out) {
    if (!out || index < 0) return 0;
    const auto packages = selected_packages(state());
    if ((size_t)index >= packages.size()) return 0;
    const Package& package = *packages[(size_t)index];
    std::memset(out, 0, sizeof(*out));
    copy_text(out->id, package.id);
    copy_text(out->version, package.version);
    copy_text(out->name, package.name);
    copy_text(out->author, package.author);
    copy_text(out->description, package.description);
    copy_text(out->license, package.license);
    out->removable = 1;
    out->option_count = 0;
    for (const Feature& feature : package.features) {
        if (feature_enabled(state(), package, feature)) out->enabled = 1;
        out->option_count += (int)std::count_if(
            package.options.begin(), package.options.end(),
            [&](const Option& option) {
                return option.feature_id == feature.id;
            });
    }
    out->has_error = std::any_of(
        state().validation.diagnostics.begin(),
        state().validation.diagnostics.end(),
        [&](const Diagnostic& diagnostic) {
            return diagnostic.package_id == package.id;
        });
    copy_text(out->status, out->has_error ? "Needs attention" : "");
    return 1;
}

int provider_option_get(void*, const char*, int,
                        RecompLauncherCModOption*) {
    return 0;
}

int provider_choice_get(void*, const char*, const char*, int,
                        RecompLauncherCModChoice*) {
    return 0;
}

int provider_version_count(void*, const char* package_id) {
    if (!package_id) return 0;
    const auto package = state().packages.find(package_id);
    return package == state().packages.end() ? 0 :
                                              (int)package->second.size();
}

int provider_version_get(void*, const char* package_id, int index,
                         RecompLauncherCModVersion* out) {
    if (!package_id || !out || index < 0) return 0;
    const auto package = state().packages.find(package_id);
    if (package == state().packages.end() ||
        (size_t)index >= package->second.size())
        return 0;
    auto version = package->second.begin();
    std::advance(version, index);
    std::memset(out, 0, sizeof(*out));
    copy_text(out->version, version->first);
    const Package* selected = selected_package(state(), package_id);
    out->selected = selected && selected->version == version->first;
    out->removable = !out->selected;
    if (out->selected) {
        out->removable = std::none_of(
            selected->features.begin(), selected->features.end(),
            [&](const Feature& feature) {
                return feature_enabled(state(), *selected, feature);
            });
    }
    return 1;
}

int provider_install(void*, const char* archive_path) {
    if (!archive_path) return 0;
    std::string id;
    std::string version;
    std::string error;
    if (!install_archive(state(), archive_path, &id, &version, &error) ||
        !scan(state(), &error)) {
        state().error = error;
        return 0;
    }
    state().selections[id].version = version;
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_remove(void*, const char* package_id,
                    const char* version) {
    if (!package_id || !version) return 0;
    const Package* selected = selected_package(state(), package_id);
    if (selected && selected->version == version &&
        std::any_of(selected->features.begin(), selected->features.end(),
                    [&](const Feature& feature) {
                        return feature_enabled(state(), *selected, feature);
                    })) {
        state().error = "Disable this package's features before removing it.";
        return 0;
    }
    std::error_code ec;
    const fs::path path =
        state().root / "packages" / package_id / version;
    if (!fs::exists(path) || !fs::remove_all(path, ec) || ec) {
        state().error = "Cannot remove package version.";
        return 0;
    }
    std::string error;
    if (!scan(state(), &error)) {
        state().error = error;
        return 0;
    }
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_enable(void*, const char* package_id, int enabled) {
    if (!package_id) return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package) return 0;
    for (const Feature& feature : package->features) {
        FeatureSelection& selection =
            package_selection(state(), *package).features[feature.id];
        selection.enabled = enabled != 0;
        selection.has_enabled = true;
    }
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_select(void*, const char* package_id,
                    const char* version) {
    if (!package_id || !version) return 0;
    const auto package = state().packages.find(package_id);
    if (package == state().packages.end() ||
        package->second.find(version) == package->second.end()) {
        state().error = "Unknown package version.";
        return 0;
    }
    state().selections[package_id].version = version;
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_set_option(void*, const char*, const char*,
                        const char*) {
    state().error = "Package-level options are not used; edit the feature.";
    return 0;
}

int provider_commit(void*, const char* image_path) {
    std::string error;
    if (!mod_runtime_commit_impl(
            image_path ? fs::path(image_path) : fs::path(), true, &error)) {
        state().error = error;
        return 0;
    }
    state().error.clear();
    return 1;
}

int provider_commit_netplay(void*, const char*) {
    Runtime& runtime = state();
    Runtime saved;
    saved.root = runtime.root;
    saved.state_root = runtime.state_root;
    if (!load_state(saved, &runtime.error)) return 0;
    // Only the host recording choice may be committed from a vanilla lobby.
    // Staged presentation/gameplay choices must not overwrite offline choices.
    if (const Package* package = diagnostic_replay_package(runtime)) {
        const auto& choice = package_selection(runtime, *package)
            .features[kDiagnosticReplayFeature];
        if (choice.has_enabled) {
            auto& destination = saved.selections[kDiagnosticReplayPackage];
            auto& feature = destination.features[kDiagnosticReplayFeature];
            const bool changed = !feature.has_enabled ||
                feature.enabled != choice.enabled;
            if (destination.version.empty()) destination.version = package->version;
            feature.enabled = choice.enabled;
            feature.has_enabled = true;
            if (changed && !save_state(saved, &runtime.error)) return 0;
        }
    }
    runtime.selections = std::move(saved.selections);
    runtime.committed = {};
    runtime.committed_options.clear();
    runtime.committed_asset_paths.clear();
    runtime.committed_cheats.clear();
    runtime.adaptive_view_enabled = false;
    runtime.internal_resolution = 0;
    runtime.view_width = 0;
    runtime.diagnostic_replay_enabled =
        mod_runtime_saved_diagnostic_replay_enabled(runtime.state_root);
    gba_mod_disable_all_function_hooks();
    gba_mod_audio_reset();
    gba::foreign_presentation_internal::clear();
    runtime.error.clear();
    return 1;
}

const char* provider_error(void*) {
    return state().error.c_str();
}

int provider_feature_count(void*) {
    return (int)selected_features(state()).size();
}

int provider_feature_get(void*, int index,
                         RecompLauncherCModFeature* out) {
    if (!out || index < 0) return 0;
    const auto features = selected_features(state());
    if ((size_t)index >= features.size()) return 0;
    const Package& package = *features[(size_t)index].package;
    const Feature& feature = *features[(size_t)index].feature;
    std::memset(out, 0, sizeof(*out));
    copy_text(out->id, feature.id);
    copy_text(out->package_id, package.id);
    copy_text(out->package_version, package.version);
    copy_text(out->package_name, package.name);
    copy_text(out->name, feature.name);
    copy_text(out->author, package.author);
    if (package.backup_save) {
        std::string text = feature.description;
        if (!text.empty()) text += "\n\n";
        text += "Uses your regular save. Before the first change, the game keeps a one-time "
                ".bak backup of your existing save. Turning this mod off keeps your progress.";
        copy_text(out->description, text);
    } else {
        copy_text(out->description, feature.description);
    }
    copy_text(out->group, feature.group);
    out->enabled = feature_enabled(state(), package, feature);
#if defined(RECOMP_LAUNCHER_HAS_MOD_TOGGLE_WARNING)
    if (!out->enabled && package.backup_save) {
        copy_text(out->toggle_warning,
            "This mod can permanently change your regular save. Before the first write, "
            "the game backs up your existing save once as a .bak file. Later changes "
            "will not replace that backup. Disabling the mod does not undo saved rewards.");
    }
#endif
    out->option_count = (int)std::count_if(
        package.options.begin(), package.options.end(),
        [&](const Option& option) {
            return option.feature_id == feature.id;
        });
    out->has_error = std::any_of(
        state().validation.diagnostics.begin(),
        state().validation.diagnostics.end(),
        [&](const Diagnostic& diagnostic) {
            return diagnostic.package_id == package.id &&
                   diagnostic.feature_id == feature.id;
        });
    copy_text(out->status, out->has_error ? "Needs attention" : "");
    return 1;
}

int provider_feature_option_get(
    void*, const char* package_id, const char* feature_id, int index,
    RecompLauncherCModOption* out) {
    if (!package_id || !feature_id || !out || index < 0) return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package || !find_feature(*package, feature_id)) return 0;
    std::vector<const Option*> options;
    for (const Option& option : package->options)
        if (option.feature_id == feature_id) options.push_back(&option);
    if ((size_t)index >= options.size()) return 0;
    const Option& option = *options[(size_t)index];
    const Feature& feature = *find_feature(*package, feature_id);
    std::memset(out, 0, sizeof(*out));
    copy_text(out->id, option.id);
    copy_text(out->label, option.label);
    copy_text(out->description, option.description);
    copy_text(out->group, option.group);
    copy_text(out->value, option_value(state(), *package, feature, option));
    copy_text(out->default_value, option.default_value);
    out->type = option.type == OptionType::Boolean
        ? RECOMP_MOD_OPTION_BOOLEAN
        : option.type == OptionType::Choice
            ? RECOMP_MOD_OPTION_CHOICE : RECOMP_MOD_OPTION_INTEGER;
    out->min_value = option.min_value;
    out->max_value = option.max_value;
    out->step = option.step;
    out->choice_count = (int)option.choices.size();
    return 1;
}

int provider_feature_choice_get(
    void*, const char* package_id, const char* feature_id,
    const char* option_id, int index, RecompLauncherCModChoice* out) {
    if (!package_id || !feature_id || !option_id ||
        !out || index < 0)
        return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package) return 0;
    const Option* option =
        find_option(*package, feature_id, option_id);
    if (!option || (size_t)index >= option->choices.size()) return 0;
    std::memset(out, 0, sizeof(*out));
    copy_text(out->value, option->choices[(size_t)index].value);
    copy_text(out->label, option->choices[(size_t)index].label);
    return 1;
}

int provider_feature_enable(void*, const char* package_id,
                            const char* feature_id, int enabled) {
    if (!package_id || !feature_id) return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package || !find_feature(*package, feature_id)) return 0;
    FeatureSelection& selection =
        package_selection(state(), *package).features[feature_id];
    selection.enabled = enabled != 0;
    selection.has_enabled = true;
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_feature_set_option(
    void*, const char* package_id, const char* feature_id,
    const char* option_id, const char* value) {
    if (!package_id || !feature_id || !option_id || !value) return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package) return 0;
    const Feature* feature = find_feature(*package, feature_id);
    const Option* option =
        find_option(*package, feature_id, option_id);
    if (!feature || !option) return 0;
    std::string error;
    if (!validate_option_value(*option, value, &error)) {
        state().error = error;
        return 0;
    }
    package_selection(state(), *package)
        .features[feature->id].values[option->id] = value;
    refresh_validation();
    state().error.clear();
    return 1;
}

int provider_diagnostic_count(void*, const char* package_id,
                              const char* feature_id) {
    if (!package_id || !feature_id) return 0;
    return (int)std::count_if(
        state().validation.diagnostics.begin(),
        state().validation.diagnostics.end(),
        [&](const Diagnostic& diagnostic) {
            return diagnostic.package_id == package_id &&
                   diagnostic.feature_id == feature_id;
        });
}

int provider_resource_count(void*, const char* package_id,
                            const char* feature_id) {
    if (!package_id || !feature_id) return 0;
    const Package* package = selected_package(state(), package_id);
    if (!package || !target_matches(*package, state()) ||
        !find_feature(*package, feature_id)) return 0;
    return (int)std::count_if(package->required_assets.begin(),
        package->required_assets.end(), [&](const RequiredAsset& asset) {
            return asset.feature_id == feature_id;
        });
}

int provider_resource_get(void*, const char* package_id,
                          const char* feature_id, int index,
                          RecompLauncherCModResource* out) {
    if (!out || index < 0 ||
        !provider_resource_count(nullptr, package_id, feature_id)) return 0;
    const Package& package = *selected_package(state(), package_id);
    for (const RequiredAsset& asset : package.required_assets) {
        if (asset.feature_id != feature_id || index-- != 0) continue;
        std::memset(out, 0, sizeof(*out));
        copy_text(out->id, asset.id);
        copy_text(out->label, asset.name);
        copy_text(out->description, asset.purpose);
        copy_text(out->file_description, asset.name);
        std::string patterns;
        for (const std::string& extension : asset.extensions) {
            if (!patterns.empty()) patterns += ',';
            patterns += "*." + extension;
        }
        copy_text(out->file_patterns, patterns);
        copy_text(out->format, "file");
        out->required = 1;
        const auto& paths = package_selection(state(), package).asset_paths;
        const auto path = paths.find(asset.id);
        if (path != paths.end()) copy_text(out->path, path->second);
        const Feature& feature = *find_feature(package, feature_id);
        // Validation runs on edits and again at commit. Getters must not hash
        // a potentially large source file on every launcher drawing frame.
        out->verified = out->path[0] && feature_enabled(state(), package, feature);
        copy_text(out->status, out->path[0] ? "Selected; checked when enabled."
                                          : "Select the required file.");
        for (const Diagnostic& diagnostic : state().validation.diagnostics) {
            if (diagnostic.package_id == package_id &&
                diagnostic.feature_id == feature_id &&
                diagnostic.resource == "asset:" + asset.id) {
                out->verified = 0;
                copy_text(out->status, diagnostic.message);
            }
        }
        if (out->verified) copy_text(out->status, "Selected file verified.");
        return 1;
    }
    return 0;
}

int provider_resource_set_path(void*, const char* package_id,
                               const char* feature_id,
                               const char* resource_id, const char* path) {
    if (!resource_id || !path ||
        !provider_resource_count(nullptr, package_id, feature_id)) return 0;
    Runtime& runtime = state();
    const Package& package = *selected_package(runtime, package_id);
    for (const RequiredAsset& asset : package.required_assets) {
        if (asset.feature_id != feature_id || asset.id != resource_id) continue;
        if (*path) {
            RequiredAssetPickerSpec spec = required_asset_spec(asset);
            bind_required_asset_spec(&spec);
            AssetResult result = validate_asset_path(path, spec.spec);
            if (!result.ok) { runtime.error = result.error; return 0; }
        }
        auto& paths = package_selection(runtime, package).asset_paths;
        const auto before = paths.find(asset.id);
        const bool had_path = before != paths.end();
        const std::string old_path = had_path ? before->second : std::string{};
        if (*path) paths[asset.id] = path;
        else paths.erase(asset.id);
        if (!save_state(runtime, &runtime.error)) {
            if (had_path) paths[asset.id] = old_path;
            else paths.erase(asset.id);
            return 0;
        }
        refresh_validation();
        runtime.error.clear();
        return 1;
    }
    runtime.error = "Unknown required file.";
    return 0;
}

int provider_diagnostic_get(
    void*, const char* package_id, const char* feature_id,
    int index, RecompLauncherCModDiagnostic* out) {
    if (!package_id || !feature_id || !out || index < 0) return 0;
    for (const Diagnostic& diagnostic : state().validation.diagnostics) {
        if (diagnostic.package_id != package_id ||
            diagnostic.feature_id != feature_id)
            continue;
        if (index-- != 0) continue;
        std::memset(out, 0, sizeof(*out));
        out->severity = RECOMP_MOD_DIAGNOSTIC_ERROR;
        copy_text(out->resource, diagnostic.resource);
        copy_text(out->message, diagnostic.message);
        copy_text(out->related_package_id,
                  diagnostic.related_package_id);
        copy_text(out->related_feature_id,
                  diagnostic.related_feature_id);
        return 1;
    }
    return 0;
}

RecompLauncherCModProvider provider = {
    nullptr,
    provider_package_count,
    provider_package_get,
    provider_option_get,
    provider_choice_get,
    provider_version_count,
    provider_version_get,
    provider_install,
    provider_remove,
    provider_enable,
    provider_select,
    provider_set_option,
    provider_commit,
    provider_error,
    provider_feature_count,
    provider_feature_get,
    provider_feature_option_get,
    provider_feature_choice_get,
    provider_feature_enable,
    provider_feature_set_option,
    provider_diagnostic_count,
    provider_diagnostic_get,
    ".gbamod",
    "GBA mod package",
    provider_commit_netplay,
    provider_resource_count,
    provider_resource_get,
    provider_resource_set_path,
};
#endif

}  // namespace

bool mod_runtime_initialize(const fs::path& root,
                            const std::string& game_id,
                            const std::string& rom_sha1,
                            std::string* error,
                            const fs::path& state_root) {
    // Reinitialization is an authorization boundary too.  A malformed or
    // rejected new catalog cannot retain a prior plugin's producer callback or
    // native-output policy while the runtime is deciding what is committed.
    gba_mod_audio_reset();
    Runtime& runtime = state();
    runtime = {};
    // Keep this explicit: an initialize failure must never leave a prior
    // committed external-asset path reachable through the plugin API.
    runtime.committed_asset_paths.clear();
    runtime.committed_options.clear();
    runtime.committed_cheats.clear();
    runtime.root = root;
    runtime.state_root = state_root.empty() ? root : state_root;
    runtime.game_id = game_id;
    runtime.rom_sha1 = rom_sha1;
    if (game_id.empty() || !valid_sha1(rom_sha1)) {
        set_error(error, "invalid GBA mod target identity");
        return false;
    }
    clean_stale_asset_workspaces(runtime.state_root);
    if (!scan(runtime, &runtime.error) ||
        !load_state(runtime, &runtime.error) ||
        !import_legacy_diagnostic_replay(runtime, &runtime.error)) {
        set_error(error, runtime.error);
        return false;
    }
    runtime.validation = validate(runtime);
    runtime.initialized = true;
    runtime.error.clear();
    return true;
}

bool resolve_required_assets(Runtime& runtime, bool allow_picker,
                             std::string* error) {
    for (const auto& [id, versions] : runtime.packages) {
        (void)versions;
        const Package* package = selected_package(runtime, id);
        if (!package || !target_matches(*package, runtime))
            continue;
        PackageSelection& selection = package_selection(runtime, *package);
        for (const RequiredAsset& asset : package->required_assets) {
            const Feature* owner = find_feature(*package, asset.feature_id);
            if (!owner || !feature_enabled(runtime, *package, *owner)) continue;
            RequiredAssetPickerSpec spec = required_asset_spec(asset);
            bind_required_asset_spec(&spec);
            const auto prior = selection.asset_paths.find(asset.id);
            const std::string path = prior == selection.asset_paths.end()
                ? std::string{} : prior->second;
            // persist_cache=false means this only uses state.toml. The dummy
            // child path supplies the executable directory for the platform
            // picker without creating a sidecar cache.
            const fs::path picker_argv0 = runtime.root.parent_path() /
                                          "gbarecomp-mod-asset-picker.exe";
            AssetResult resolved = allow_picker
                ? resolve_asset(path, spec.spec, picker_argv0.string())
                : validate_asset_path(path, spec.spec);
            if (!resolved.ok) {
                set_error(error, "Required asset '" + asset.name +
                                 "' was not accepted: " + resolved.error);
                return false;
            }
            selection.asset_paths[asset.id] = resolved.path;
        }
    }
    return true;
}

bool mod_runtime_commit_impl(const fs::path& rom_path, bool allow_picker,
                             std::string* error) {
    Runtime& runtime = state();
    if (!runtime.initialized) return true;
    runtime.committed_asset_paths.clear();
    runtime.committed_options.clear();
    runtime.committed_cheats.clear();
    if (!rom_path.empty()) {
        std::string digest;
        if (rom_archives_available()) {
            // The selected path can be a container. Verify the same decoded
            // identity as the launcher/runtime, without extracting it.
            const auto utf8 = rom_path.u8string();
            std::vector<std::uint8_t> rom;
            if (!read_rom_input(std::string(utf8.begin(), utf8.end()),
                                runtime.rom_sha1.c_str(), &rom, &runtime.error)) {
                set_error(error, runtime.error);
                return false;
            }
            digest = gba::sha1(rom.data(), rom.size()).hex();
        } else if (!sha1_file(rom_path, digest, &runtime.error)) {
            // Raw-only consumers retain the original streaming/size policy.
            set_error(error, runtime.error);
            return false;
        }
        if (digest != runtime.rom_sha1) {
            runtime.error =
                "The selected ROM does not match this mod catalog target.";
            set_error(error, runtime.error);
            return false;
        }
    }
    // Only the launcher provider's Commit action may open a picker. Normal
    // runtime/headless commits remain noninteractive and fail closed.
    if (!resolve_required_assets(runtime, allow_picker, &runtime.error)) {
        runtime.validation = validate(runtime);
        set_error(error, runtime.error);
        return false;
    }
    runtime.validation = validate(runtime);
    if (!runtime.validation.ok) {
        runtime.error = "Resolve the highlighted mod conflicts before Play.";
        set_error(error, runtime.error);
        return false;
    }
    if (!save_state(runtime, &runtime.error)) {
        set_error(error, runtime.error);
        return false;
    }
    runtime.committed = runtime.validation;
    for (const auto& [id, versions] : runtime.packages) {
        (void)versions;
        const Package* package = selected_package(runtime, id);
        if (!package || !target_matches(*package, runtime))
            continue;
        const PackageSelection& selection = package_selection(runtime, *package);
        for (const Option& option : package->options) {
            const Feature* owner = find_feature(*package, option.feature_id);
            if (owner && feature_enabled(runtime, *package, *owner))
                runtime.committed_options[package->id][owner->id][option.id] =
                    option_value(runtime, *package, *owner, option);
        }
        for (const RequiredAsset& asset : package->required_assets) {
            const Feature* owner = find_feature(*package, asset.feature_id);
            if (!owner || !feature_enabled(runtime, *package, *owner)) continue;
            const auto path = selection.asset_paths.find(asset.id);
            if (path != selection.asset_paths.end())
                runtime.committed_asset_paths[package->id][asset.id] = path->second;
        }
        for (const CheatRecord& cheat : package->cheats) {
            const Feature* owner = find_feature(*package, cheat.feature_id);
            if (owner && feature_enabled(runtime, *package, *owner))
                runtime.committed_cheats.push_back(
                    {package->id, owner->id, cheat.program});
        }
    }
    runtime.error.clear();
    return true;
}

bool mod_runtime_commit(const fs::path& rom_path, std::string* error) {
    return mod_runtime_commit_impl(rom_path, false, error);
}

void mod_runtime_request_save_backup() {
    state().backup_requested = true;
}

bool mod_runtime_feature_enabled(const char* package_id, const char* feature_id) {
    auto& runtime = state();
    const auto* package = selected_package(runtime, package_id);
    if (!package || !target_matches(*package, runtime)) return false;
    const auto* feature = find_feature(*package, feature_id);
    return feature && feature_enabled(runtime, *package, *feature);
}

bool mod_runtime_save_backup() {
    auto& runtime = state();
    if (runtime.backup_requested) return true;
    for (const auto& item : runtime.packages) {
        const auto* package = selected_package(runtime, item.first);
        if (!package || !package->backup_save || !target_matches(*package, runtime)) continue;
        for (const auto& feature : package->features)
            if (feature_enabled(runtime, *package, feature)) return true;
    }
    return false;
}

int mod_runtime_saved_diagnostic_replay_enabled(const fs::path& root) {
    Runtime saved;
    saved.root = root;
    saved.state_root = root;
    if (!load_state(saved, nullptr)) return -1;
    const auto package = saved.selections.find(kDiagnosticReplayPackage);
    if (package != saved.selections.end()) {
        const auto feature = package->second.features.find(kDiagnosticReplayFeature);
        if (feature != package->second.features.end() && feature->second.has_enabled)
            return feature->second.enabled ? 1 : 0;
    }
    const auto legacy = legacy_diagnostic_replay_selection(saved);
    return legacy.has_value() ? (*legacy ? 1 : 0) : -1;
}

void mod_runtime_activate_plugins() {
    Runtime& runtime = state();
    if (!runtime.initialized) return;
    runtime.adaptive_view_enabled = false;
    runtime.diagnostic_replay_enabled = -1;
    runtime.internal_resolution = 0;
    runtime.view_width = 0;
    // Presentation belongs to the currently committed plugin set. Clear the
    // old immutable buffer before reset callbacks so disabling/recommitting a
    // package can never leave a stale foreign frame on screen.
    gba::foreign_presentation_internal::clear();
    // Registration alone must never alter guest behavior. Every activation
    // pass starts from stock entry-hook state; selected trusted plugins opt in
    // again from their activation callback.
    gba_mod_disable_all_function_hooks();
    // PCM registration is inert. Reset restores both its bounded voice pool
    // and disabled-source state before the selected trusted plugin opts in.
    gba_mod_audio_reset();
    for (GBAModActivationCallback callback : reset_callbacks())
        if (callback) callback();
    for (const ResolvedPlugin& plugin : runtime.committed.plugins) {
        if (!plugin.callback) continue;
        // No plugin-facing header exposes this gate. The local destructor
        // closes it on every callback exit path.
        gbarecomp::mod_audio_engine_private::begin_stream_activation();
        struct CloseStreamActivation {
            ~CloseStreamActivation() {
                gbarecomp::mod_audio_engine_private::end_stream_activation();
            }
        } close_stream_activation;
        plugin.callback();
    }
    // Host recording has its own visible control. Apply it last so a
    // presentation reset/activation cannot couple recording to its choice.
    if (const Package* package = diagnostic_replay_package(runtime)) {
        const Feature& feature = *find_feature(*package, kDiagnosticReplayFeature);
        (void)gba_mod_set_diagnostic_replay_enabled(
            feature_enabled(runtime, *package, feature) ? 1 : 0);
    }
}

const RecompLauncherCModProvider* mod_runtime_launcher_provider() {
#if defined(GBARECOMP_MOD_UI)
    return &provider;
#else
    return nullptr;
#endif
}

std::size_t mod_runtime_committed_cheat_count() {
    return state().committed_cheats.size();
}

std::vector<std::string> mod_runtime_committed_cheat_names() {
    std::vector<std::string> names;
    for (const Runtime::CommittedCheat& cheat : state().committed_cheats)
        names.push_back(cheat.package_id + "/" + cheat.feature_id);
    return names;
}

void mod_runtime_run_cheats(const codebreaker::Memory& memory) {
    for (const Runtime::CommittedCheat& cheat : state().committed_cheats)
        codebreaker::run(cheat.program, memory);
}

std::vector<codebreaker::NamedProgram> mod_runtime_committed_cheat_programs() {
    std::vector<codebreaker::NamedProgram> programs;
    for (const auto& cheat : state().committed_cheats) {
        const auto id = cheat.package_id + "/" + cheat.feature_id;
        programs.push_back({id, id, cheat.program});
    }
    return programs;
}

const char* mod_runtime_required_asset_path(const std::string& package_id,
                                            const std::string& asset_id) {
    const Runtime& runtime = state();
    const auto package = runtime.committed_asset_paths.find(package_id);
    if (package == runtime.committed_asset_paths.end()) return nullptr;
    const auto asset = package->second.find(asset_id);
    return asset == package->second.end() ? nullptr : asset->second.c_str();
}


bool mod_runtime_read_required_asset(const std::string& package_id,
    const std::string& asset_id, std::vector<std::uint8_t>* bytes,
    std::string* error, const ModAssetMember* member) {
    const auto fail = [&](const std::string& message) { set_error(error, message); return false; };
    if (!bytes) return fail("Missing asset byte destination");
    const char* committed_path = mod_runtime_required_asset_path(package_id, asset_id);
    if (!committed_path) return fail("Select the required mod input before Play");
    Runtime& runtime = state();
    const Package* package = selected_package(runtime, package_id);
    if (!package) return fail("The selected mod package is unavailable");
    const auto found = std::find_if(package->required_assets.begin(), package->required_assets.end(),
        [&](const RequiredAsset& asset) { return asset.id == asset_id; });
    if (found == package->required_assets.end()) return fail("The mod input is not declared by this package");
    RequiredAssetPickerSpec spec = required_asset_spec(*found);
    bind_required_asset_spec(&spec);
    AssetResult checked = validate_asset_path(committed_path, spec.spec);
    if (!checked.ok) return fail(checked.error);
    if (!member) {
        *bytes = std::move(checked.bytes);
        if (error) error->clear();
        return true;
    }
    if (!member->name || !*member->name || !member->sha1 || !valid_sha1(member->sha1) ||
        !member->size || member->size > 32u * 1024u * 1024u || !asset_workspace_member(member->name))
        return fail("Invalid required ZIP member declaration");
    std::vector<recomp::mods::ZipEntry> entries;
    if (!recomp::mods::parse_zip(checked.bytes, entries, error)) return false;
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& item) {
        return !item.directory && item.name == member->name;
    });
    if (entry == entries.end() || entry->size != member->size ||
        std::count_if(entries.begin(), entries.end(), [&](const auto& item) {
            return item.name == member->name;
        }) != 1) return fail("The archive does not contain the exact required member");
    std::error_code ec;
    fs::create_directories(runtime.state_root, ec);
    if (ec) return fail("Cannot create the mod input workspace: " + ec.message());
    fs::path staging;
    const auto nonce = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        auto candidate = runtime.state_root / (".asset-read-v1-" + std::to_string(asset_workspace_pid()) + "-" +
            std::to_string(nonce) + "-" + std::to_string(attempt));
        if (fs::create_directory(candidate, ec)) { staging = std::move(candidate); break; }
        if (ec) return fail("Cannot create the mod input workspace: " + ec.message());
    }
    if (staging.empty()) return fail("Cannot reserve the mod input workspace");
    {
        std::ofstream owner(staging / kAssetWorkspaceOwner, std::ios::binary | std::ios::trunc);
        owner << "gbarecomp-asset-read-v1 " << asset_workspace_pid() << ' ' << member->size << ' '
              << std::quoted(member->name) << '\n';
        owner.close();
        if (!owner) return fail("Cannot register the mod input workspace");
    }
    struct Cleanup {
        fs::path root;
        fs::path path;
        ~Cleanup() { remove_asset_workspace(root, path, true); }
    } cleanup{runtime.state_root, staging};
    // Entries are unchanged parser results; only the requested member is extracted.
    if (!recomp::mods::extract_zip(checked.bytes, {*entry}, staging, error)) return false;
    std::vector<std::uint8_t> decoded;
    if (!read_file(staging / fs::u8path(member->name), decoded, error)) return false;
    if (decoded.size() != member->size || gba::sha1(decoded.data(), decoded.size()).hex() != member->sha1)
        return fail("The extracted mod input does not match its supported identity");
    *bytes = std::move(decoded);
    if (error) error->clear();
    return true;
}

}  // namespace gbarecomp

extern "C" int gba_mod_register_activation_plugin(
    const char* id, GBAModActivationCallback callback) {
    if (!id || !callback || !gbarecomp::valid_id(id)) return 0;
    auto& plugins = gbarecomp::registered_plugins();
    const auto prior = plugins.find(id);
    if (prior != plugins.end() && prior->second.activation != callback)
        return 0;
    plugins[id].activation = callback;
    return 1;
}

extern "C" int gba_mod_register_reset_callback(
    GBAModActivationCallback callback) {
    if (!callback) return 0;
    auto& callbacks = gbarecomp::reset_callbacks();
    if (std::find(callbacks.begin(), callbacks.end(), callback) ==
        callbacks.end())
        callbacks.push_back(callback);
    return 1;
}

extern "C" int gba_mod_set_adaptive_view_enabled(int enabled) {
    gbarecomp::state().adaptive_view_enabled = enabled != 0;
    return 1;
}

extern "C" int gba_mod_adaptive_view_enabled(void) {
    return gbarecomp::state().adaptive_view_enabled ? 1 : 0;
}

extern "C" int gba_mod_set_diagnostic_replay_enabled(int enabled) {
    if (enabled != 0 && enabled != 1) return 0;
    gbarecomp::state().diagnostic_replay_enabled = enabled;
    return 1;
}

extern "C" int gba_mod_diagnostic_replay_enabled(void) {
    return gbarecomp::state().diagnostic_replay_enabled;
}

extern "C" int gba_mod_set_view_width(int width) {
    if (width != 0 && (width < 240 || width > 65535)) return 0;
    gbarecomp::state().view_width = width;
    return 1;
}

extern "C" int gba_mod_view_width(void) {
    return gbarecomp::state().view_width;
}

extern "C" const char* gba_mod_option_value(
    const char* package_id, const char* feature_id, const char* option_id) {
    if (!package_id || !feature_id || !option_id) return nullptr;
    const auto& options = gbarecomp::state().committed_options;
    const auto package = options.find(package_id);
    if (package == options.end()) return nullptr;
    const auto feature = package->second.find(feature_id);
    if (feature == package->second.end()) return nullptr;
    const auto option = feature->second.find(option_id);
    return option == feature->second.end() ? nullptr : option->second.c_str();
}

extern "C" int gba_mod_committed_plugin_package(const char* plugin_id,
                                                  char* package_id, size_t package_id_cap,
                                                  char* root, size_t root_cap) {
    if (!plugin_id || !package_id || !root || !gbarecomp::valid_id(plugin_id)) return 0;
    const auto& runtime = gbarecomp::state();
    const auto& plugins = runtime.committed.plugins;
    const auto found = std::find_if(plugins.begin(), plugins.end(),
        [plugin_id](const gbarecomp::ResolvedPlugin& plugin) {
            return plugin.id == plugin_id;
        });
    if (found == plugins.end()) return 0;
    const gbarecomp::Package* package =
        gbarecomp::selected_package(runtime, found->package_id);
    if (!package) return 0;
    const std::string path = package->root.string();
    if (found->package_id.size() >= package_id_cap || path.size() >= root_cap) return 0;
    std::memcpy(package_id, found->package_id.c_str(), found->package_id.size() + 1);
    std::memcpy(root, path.c_str(), path.size() + 1);
    return 1;
}

extern "C" int gba_mod_publish_foreign_background(const char* plugin_id,
                                                    const uint16_t* pixels) {
    if (!plugin_id || !pixels || !gbarecomp::valid_id(plugin_id)) return 0;
    const auto& plugins = gbarecomp::state().committed.plugins;
    const auto found = std::find_if(plugins.begin(), plugins.end(),
        [plugin_id](const gbarecomp::ResolvedPlugin& plugin) {
            return plugin.id == plugin_id;
        });
    if (found == plugins.end()) return 0;
    gba::foreign_presentation_internal::set_background(pixels);
    return 1;
}

extern "C" void gba_mod_clear_foreign_background(void) {
    gba::foreign_presentation_internal::set_background(nullptr);
}

extern "C" int gba_mod_publish_foreign_obj_focus(
    const char* plugin_id, const GbaForeignObjFocusTransform* focus) {
    if (!plugin_id || !focus || !gbarecomp::valid_id(plugin_id) ||
        focus->abi_version != GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION ||
        focus->source_radius_x > gba::GbaPpu::kScreenWidth ||
        focus->source_radius_y > gba::GbaPpu::kScreenHeight ||
        (focus->source_obj_scale_q8_8 != 0 &&
         (focus->source_obj_scale_q8_8 < GBA_FOREIGN_OBJ_FOCUS_SCALE_MIN_Q8_8 ||
          focus->source_obj_scale_q8_8 > GBA_FOREIGN_OBJ_FOCUS_SCALE_MAX_Q8_8 ||
          (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0)) ||
        focus->reserved != 0 ||
         focus->hud_bg_layer_mask > 0x0fu ||
         focus->hud_bg_map_rect_count > GBA_FOREIGN_OBJ_FOCUS_MAX_HUD_BG_MAP_RECTS ||
         focus->hud_bg_reserved != 0 ||
         ((focus->hud_bg_map_rect_count == 0 &&
           (focus->hud_bg_layer_mask != 0 ||
            focus->hud_bg_map_tile_x != 0 || focus->hud_bg_map_tile_y != 0 ||
            focus->hud_bg_map_tile_width != 0 || focus->hud_bg_map_tile_height != 0 ||
            focus->hud_bg_output_x != 0 || focus->hud_bg_output_y != 0 ||
            focus->hud_bg_output_width != 0 || focus->hud_bg_output_height != 0)) ||
          (focus->hud_bg_map_rect_count == 1 &&
           (focus->hud_bg_layer_mask == 0 ||
            focus->hud_bg_map_tile_width == 0 || focus->hud_bg_map_tile_height == 0 ||
            focus->hud_bg_map_tile_x >= 64 || focus->hud_bg_map_tile_y >= 64 ||
            static_cast<unsigned>(focus->hud_bg_map_tile_x) + focus->hud_bg_map_tile_width > 64 ||
            static_cast<unsigned>(focus->hud_bg_map_tile_y) + focus->hud_bg_map_tile_height > 64 ||
            focus->hud_bg_output_width == 0 || focus->hud_bg_output_height == 0 ||
            focus->hud_bg_output_x >= gba::GbaPpu::kScreenWidth ||
            focus->hud_bg_output_y >= gba::GbaPpu::kScreenHeight ||
            static_cast<unsigned>(focus->hud_bg_output_x) + focus->hud_bg_output_width > gba::GbaPpu::kScreenWidth ||
            static_cast<unsigned>(focus->hud_bg_output_y) + focus->hud_bg_output_height > gba::GbaPpu::kScreenHeight))) ||
        (focus->flags & ~(GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED |
                          GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY |
                          GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE |
                          GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY |
                          GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING |
                          GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM)) != 0 ||
        ((focus->flags &
          GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM) != 0 &&
         (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0) ||
        ((focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0 &&
         (focus->source_obj_tile_count == 0 ||
          focus->source_obj_tile_base >= 1024u ||
          static_cast<unsigned>(focus->source_obj_tile_base) +
              static_cast<unsigned>(focus->source_obj_tile_count) > 1024u ||
          (focus->source_aux_obj_tile_count != 0 &&
           (focus->source_aux_obj_tile_base >= 1024u ||
            static_cast<unsigned>(focus->source_aux_obj_tile_base) +
                static_cast<unsigned>(focus->source_aux_obj_tile_count) > 1024u))))) {
        return 0;
    }
    const auto& plugins = gbarecomp::state().committed.plugins;
    const auto found = std::find_if(plugins.begin(), plugins.end(),
        [plugin_id](const gbarecomp::ResolvedPlugin& plugin) {
            return plugin.id == plugin_id;
        });
    if (found == plugins.end()) return 0;
    gba::foreign_presentation_internal::set_obj_focus(focus);
    return 1;
}

extern "C" void gba_mod_clear_foreign_obj_focus(void) {
    gba::foreign_presentation_internal::set_obj_focus(nullptr);
}

extern "C" int gba_mod_publish_foreign_screen_overlay(
    const char* plugin_id, const GbaForeignScreenOverlay* overlay) {
    if (!plugin_id || !overlay || !gbarecomp::valid_id(plugin_id) ||
        overlay->abi_version != GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION ||
        !overlay->pixels || !overlay->alpha_q4 ||
        overlay->width == 0 || overlay->height == 0 ||
        overlay->width > GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH ||
        overlay->height > GBA_FOREIGN_SCREEN_OVERLAY_MAX_HEIGHT ||
        overlay->stride < overlay->width ||
        overlay->stride > GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH ||
        overlay->reserved16 != 0 ||
        overlay->reserved32 != 0) {
        return 0;
    }
    // Validate the complete bounded alpha plane at the authorization boundary.
    // The PPU also skips a later corrupted texel so a plugin cannot turn a
    // stale/mutable descriptor into an out-of-contract visible write.
    for (std::uint32_t y = 0; y < overlay->height; ++y)
        for (std::uint32_t x = 0; x < overlay->width; ++x)
            if (overlay->alpha_q4[y * overlay->stride + x] > 16u) return 0;
    const auto& plugins = gbarecomp::state().committed.plugins;
    const auto found = std::find_if(plugins.begin(), plugins.end(),
        [plugin_id](const gbarecomp::ResolvedPlugin& plugin) {
            return plugin.id == plugin_id;
        });
    if (found == plugins.end()) return 0;
    gba::foreign_presentation_internal::set_screen_overlay(overlay);
    return 1;
}

extern "C" void gba_mod_clear_foreign_screen_overlay(void) {
    gba::foreign_presentation_internal::set_screen_overlay(nullptr);
}

extern "C" const char* gba_mod_required_asset_path(
    const char* package_id, const char* asset_id) {
    if (!package_id || !asset_id) return nullptr;
    return gbarecomp::mod_runtime_required_asset_path(package_id, asset_id);
}

extern "C" int gba_mod_runtime_initialize_c(
    const char* root, const char* game_id, const char* rom_sha1) {
    std::string error;
    return gbarecomp::mod_runtime_initialize(
        root ? fs::path(root) : fs::path("mods"),
        game_id ? game_id : "",
        rom_sha1 ? rom_sha1 : "", &error) ? 1 : 0;
}

extern "C" int gba_mod_runtime_commit_c(const char* rom_path) {
    std::string error;
    return gbarecomp::mod_runtime_commit(
        rom_path ? fs::path(rom_path) : fs::path(), &error) ? 1 : 0;
}

extern "C" void gba_mod_runtime_activate_plugins_c(void) {
    gbarecomp::mod_runtime_activate_plugins();
}

extern "C" const char* gba_mod_runtime_last_error_c(void) {
    return gbarecomp::state().error.c_str();
}

extern "C" const RecompLauncherCModProvider*
gba_mod_runtime_launcher_provider_c(void) {
    return gbarecomp::state().initialized
        ? gbarecomp::mod_runtime_launcher_provider() : nullptr;
}

extern "C" int gba_mod_set_internal_resolution(int scale) {
    if (scale < 0 || scale > int(gba::GbaHighResolutionFrame::kMaxScale)) return 0;
    gbarecomp::state().internal_resolution = scale;
    return 1;
}
extern "C" int gba_mod_internal_resolution(void) {
    return gbarecomp::state().internal_resolution;
}
