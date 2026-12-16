#include "tool_config.hpp"

#include "config.hpp"
#include "json_utils.hpp"
#include "logger.hpp"

#include <fstream>

namespace {

// Built-in rules: exactly what the hardcoded version did, so behaviour is
// unchanged when no tools.json exists.
ToolSpec make_default_spec() {
    ToolSpec spec;
    spec.header = {"file_path", "pattern", "path"};
    spec.diff_removed = "old_string";
    spec.diff_added = "new_string";
    spec.stream = {"command"};
    return spec;
}

std::vector<std::string> read_string_array(json_t* value) {
    std::vector<std::string> out;
    if (!json_is_array(value)) return out;
    size_t i;
    json_t* item;
    json_array_foreach(value, i, item) {
        if (json_is_string(item))
            out.emplace_back(json_string_value(item));
    }
    return out;
}

// Apply one JSON object on top of `spec`, leaving unnamed fields alone.
void apply_overrides(json_t* obj, ToolSpec& spec) {
    if (!json_is_object(obj)) return;

    json_t* header = json_object_get(obj, "header");
    if (json_is_array(header)) spec.header = read_string_array(header);

    json_t* stream = json_object_get(obj, "stream");
    if (json_is_array(stream)) spec.stream = read_string_array(stream);

    // An empty object - or any non-object value, e.g. "diff": false -
    // turns the two-sided rendering off entirely.
    json_t* diff = json_object_get(obj, "diff");
    if (json_is_object(diff)) {
        json_t* removed = json_object_get(diff, "removed");
        json_t* added = json_object_get(diff, "added");
        spec.diff_removed =
            json_is_string(removed) ? json_string_value(removed) : "";
        spec.diff_added =
            json_is_string(added) ? json_string_value(added) : "";
    } else if (diff != nullptr) {
        spec.diff_removed.clear();
        spec.diff_added.clear();
    }
}

} // namespace

ToolConfig::ToolConfig() : default_spec_(make_default_spec()) {
    const std::string path =
        Config::instance().get_config_dir() + "/tools.json";

    std::ifstream file(path);
    if (!file.is_open()) return;   // defaults are enough

    std::string text((std::istreambuf_iterator<char>(file)),
                     std::istreambuf_iterator<char>());
    json_error_t error;
    JsonPtr root(json_loads(text.c_str(), 0, &error));
    if (!root) {
        Logger::warn("[tools] %s is not valid JSON: %s", path.c_str(),
                     error.text);
        return;
    }

    // Borrowed pointers: the root owns them.
    apply_overrides(json_object_get(root.get(), "default"), default_spec_);

    json_t* tools = json_object_get(root.get(), "tools");
    if (!json_is_object(tools)) {
        Logger::debug("[tools] %s has no \"tools\" object", path.c_str());
        return;
    }

    const char* name;
    json_t* entry;
    json_object_foreach(tools, name, entry) {
        ToolSpec spec = default_spec_;   // start from the defaults
        apply_overrides(entry, spec);
        tools_.emplace_back(name, std::move(spec));
    }

    Logger::debug("[tools] loaded %zu tool definition(s) from %s",
                  tools_.size(), path.c_str());
}

const ToolConfig& ToolConfig::instance() {
    static const ToolConfig config;
    return config;
}

const ToolSpec& ToolConfig::spec_for(const std::string& tool) const {
    for (const auto& entry : tools_) {
        if (entry.first == tool) return entry.second;
    }
    return default_spec_;
}