#pragma once
#include "api.hpp"

namespace loki {
struct VaultFile {
    std::string id, name;
    std::int64_t size = 0;
};
struct VaultEntry {
    std::string id, name;
    std::string value;  // Only set by entry(); lists never carry values.
    std::int64_t updated = 0;
    std::vector<VaultFile> files;
};

/**
 * The account's key vault (LOKI 0.14 and later). Calls block. Until unlock() has
 * succeeded once for this device, every other call throws an ApiError whose code
 * is "vault_locked". Plain HTTP is refused except on this computer.
 */
class VaultApi {
public:
    VaultApi(const std::string& server, std::string token);
    /** Throws unless the server has a key vault. */
    void discover();
    /** `code` is an authentication or recovery code, for accounts that use them. */
    void unlock(const std::string& password, const std::string& code);
    void lock();

    std::vector<VaultEntry> entries();
    VaultEntry entry(const std::string& id);
    /** Returns the new entry's id. */
    std::string create(const std::string& name, const std::string& value);
    /** Changes only what is given. */
    void update(const std::string& id, const std::optional<std::string>& name, const std::optional<std::string>& value);
    void remove(const std::string& id);

    /** Attaches a local file, replacing one with the same name. */
    void attach(const std::string& id, const std::filesystem::path& file);
    /** Saves an attached file as `destination`, which is untouched unless the whole file arrives. */
    void download(const std::string& id, const std::string& file, const std::filesystem::path& destination);
    void detach(const std::string& id, const std::string& file);

private:
    Api api_;
};
}  // namespace loki
