// The settings page's form for a plugin (docs/DEVELOPMENT.md 3.99): what the user left in each control, turned into the
// values Store::setSettings takes. Core only, so the page and plugins_test share it.
#pragma once

#include "plugins/Manifest.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace st::plugins {

// One field of the form. `setting` is a copy, not a pointer into a Manifest: the dialog outlives the Info it was built
// from (a pointer into it read freed memory on save and sent a field named "").
struct FormField {
    Setting setting;
    std::optional<bool> on;              // boolean: the toggle
    std::optional<std::string> choice;   // select: the picked option ("" = none)
    std::optional<std::string> text;     // string / secret / number: as typed
};

struct FormValues {
    nlohmann::json values = nlohmann::json::object();
    std::string badNumber;   // the key of a number field whose text is not a number; values is incomplete then
};

// Empty text and no choice mean "back to the default" (null erases the stored value); an empty secret keeps the stored
// one. A field without a key, or one whose control was never filled, is left out.
FormValues formValues(const std::vector<FormField>& fields);

}  // namespace st::plugins
