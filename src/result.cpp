// Crimson Bridge - the {ok, code, message, data, warnings} result every command and panel action returns.
#include "common.h"

namespace wb {

json ok(json data, const std::string& msg) {
    return { {"ok", true}, {"code", "OK"}, {"message", msg}, {"data", data}, {"warnings", json::array()} };
}
json fail(const std::string& code, const std::string& msg) {
    return { {"ok", false}, {"code", code}, {"message", msg}, {"data", nullptr}, {"warnings", json::array()} };
}

} // namespace wb
