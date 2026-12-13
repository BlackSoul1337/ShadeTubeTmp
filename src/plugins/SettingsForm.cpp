#include "plugins/SettingsForm.h"

#include <stdexcept>

namespace st::plugins {

using nlohmann::json;

FormValues formValues(const std::vector<FormField>& fields) {
    FormValues out;
    for (const FormField& f : fields) {
        const Setting& s = f.setting;
        if (s.key.empty()) continue;
        if (s.type == "boolean") {
            if (f.on) out.values[s.key] = *f.on;
        } else if (s.type == "select") {
            if (f.choice) out.values[s.key] = f.choice->empty() ? json() : json(*f.choice);
        } else if (f.text) {
            const std::string& text = *f.text;
            if (s.type == "secret") {
                if (!text.empty()) out.values[s.key] = text;   // empty: keeps the stored secret
            } else if (text.empty()) {
                out.values[s.key] = nullptr;
            } else if (s.type == "number") {
                try {
                    size_t used = 0;
                    const double n = std::stod(text, &used);
                    if (used != text.size()) throw std::invalid_argument(text);
                    out.values[s.key] = n;
                } catch (const std::exception&) {
                    out.badNumber = s.key;
                    return out;
                }
            } else {
                out.values[s.key] = text;
            }
        }
    }
    return out;
}

}  // namespace st::plugins
