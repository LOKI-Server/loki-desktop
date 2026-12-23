#include "vault_api.hpp"

#include "management_api.hpp"
#include "store.hpp"

#include <curl/curl.h>
#include <memory>
#include <nlohmann/json.hpp>

using nlohmann::json;
namespace fs = std::filesystem;

namespace loki {
namespace {

std::string enc(const std::string& text) {
    std::unique_ptr<char, decltype(&curl_free)> value(curl_easy_escape(nullptr, text.c_str(), int(text.size())), curl_free);
    if (!value) throw std::runtime_error("Could not encode the request.");
    return value.get();
}
std::string entry_path(const std::string& id) { return "/vault/v1/entries/" + enc(id); }

VaultEntry parse(const json& o) {
    VaultEntry entry{o.at("id"), o.at("name"), o.value("value", ""), o.at("updated"), {}};
    for (const auto& f : o.at("files")) entry.files.push_back({f.at("id"), f.at("name"), f.at("size")});
    return entry;
}

}  // namespace

VaultApi::VaultApi(const std::string& server, std::string token)
    : api_(ManagementApi::origin(server), std::move(token)) {}

void VaultApi::discover() {
    const char* unsupported = "This server does not have a key vault yet. Update LOKI Server.";
    try {
        // Older servers answer unknown addresses with the dashboard's page.
        if (json::parse(api_.ok("GET", "/vault/v1")).value("protocol", 0) != 1) throw std::runtime_error(unsupported);
    } catch (const json::exception&) {
        throw std::runtime_error(unsupported);
    } catch (const ApiError& e) {
        if (e.status == 404) throw std::runtime_error(unsupported);
        throw;
    }
}

void VaultApi::unlock(const std::string& password, const std::string& code) {
    const auto body = json{{"current_password", password}, {"code", code}}.dump();
    api_.ok("POST", "/vault/v1/unlock", &body);
}
void VaultApi::lock() { api_.ok("DELETE", "/vault/v1/unlock"); }

std::vector<VaultEntry> VaultApi::entries() {
    std::vector<VaultEntry> out;
    const auto o = json::parse(api_.ok("GET", "/vault/v1/entries"));
    for (const auto& e : o.at("entries")) out.push_back(parse(e));
    return out;
}
VaultEntry VaultApi::entry(const std::string& id) { return parse(json::parse(api_.ok("GET", entry_path(id)))); }

std::string VaultApi::create(const std::string& name, const std::string& value) {
    const auto body = json{{"name", name}, {"value", value}}.dump();
    return json::parse(api_.ok("POST", "/vault/v1/entries", &body)).at("id");
}
void VaultApi::update(const std::string& id, const std::optional<std::string>& name,
                      const std::optional<std::string>& value) {
    if (!name && !value) return;
    json change = json::object();
    if (name) change["name"] = *name;
    if (value) change["value"] = *value;
    const auto body = change.dump();
    api_.ok("PUT", entry_path(id), &body);
}
void VaultApi::remove(const std::string& id) { api_.ok("DELETE", entry_path(id)); }

void VaultApi::attach(const std::string& id, const fs::path& file) {
    const auto name = path_utf8(file.filename());
    const auto response = api_.request("POST", entry_path(id) + "/files?name=" + enc(name), nullptr, &file);
    if (response.status < 200 || response.status >= 300) Api::fail(response);
}
void VaultApi::download(const std::string& id, const std::string& file, const fs::path& destination) {
    auto temporary = destination;
    temporary += ".part";
    std::error_code ignored;
    try {
        const auto response = api_.request("GET", entry_path(id) + "/files/" + enc(file), nullptr, nullptr, &temporary);
        if (response.status < 200 || response.status >= 300) Api::fail(response);
        fs::rename(temporary, destination);
    } catch (...) {
        fs::remove(temporary, ignored);
        throw;
    }
}
void VaultApi::detach(const std::string& id, const std::string& file) {
    api_.ok("DELETE", entry_path(id) + "/files/" + enc(file));
}

}  // namespace loki
