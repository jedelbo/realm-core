// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <realm/sync/noinst/server/token_issuer.hpp>

#include <realm/sync/config.hpp>
#include <realm/sync/network/http.hpp>
#include <realm/sync/network/network_ssl.hpp>
#include <realm/util/ascii_case.hpp>
#include <realm/util/base64.hpp>
#include <realm/util/buffer.hpp>
#include <realm/util/to_string.hpp>

#include <external/json/json.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <variant>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace realm;
using namespace realm::sync;
using namespace realm::sync::token_issuer;

namespace {

constexpr std::size_t g_salt_size = 16;
constexpr std::size_t g_hash_size = 32;
constexpr std::size_t g_max_password_size = 1024;

// Limits applied when reading parameters back from a stored hash, so that a
// damaged or tampered user file cannot make a login allocate huge amounts of
// memory.
constexpr unsigned g_min_log2_N = 10;
constexpr unsigned g_max_log2_N = 20;
constexpr std::uint64_t g_max_scrypt_memory = std::uint64_t(1) << 30; // 1 GiB

std::string base64(const void* data, std::size_t size)
{
    std::string out(util::base64_encoded_size(size), '\0');
    std::size_t n = util::base64_encode({static_cast<const char*>(data), size}, {out.data(), out.size()});
    out.resize(n);
    return out;
}

std::string base64url(std::string_view data)
{
    std::string out = base64(data.data(), data.size());
    for (char& c : out) {
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';
    }
    while (!out.empty() && out.back() == '=')
        out.pop_back();
    return out;
}

std::uint64_t scrypt_memory(std::uint64_t N, std::uint64_t r, std::uint64_t p)
{
    // As computed by OpenSSL: 128 * r * (N + p + 2) bytes, plus some slack.
    return 128 * r * (N + p + 2) + (1 << 20);
}

bool scrypt(std::string_view password, const unsigned char* salt, std::size_t salt_size, std::uint64_t N,
            std::uint64_t r, std::uint64_t p, unsigned char* out, std::size_t out_size)
{
    return EVP_PBE_scrypt(password.data(), password.size(), salt, salt_size, N, r, p, scrypt_memory(N, r, p), out,
                          out_size) == 1;
}

std::vector<std::string_view> split(std::string_view s, char sep)
{
    std::vector<std::string_view> parts;
    for (;;) {
        auto i = s.find(sep);
        parts.push_back(s.substr(0, i));
        if (i == std::string_view::npos)
            return parts;
        s.remove_prefix(i + 1);
    }
}

std::optional<std::uint64_t> parse_uint(std::string_view s, std::uint64_t max)
{
    if (s.empty() || s.size() > 10)
        return std::nullopt;
    std::uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9')
            return std::nullopt;
        v = v * 10 + std::uint64_t(c - '0');
    }
    if (v > max)
        return std::nullopt;
    return v;
}

bool is_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
           c == '-';
}

bool ends_with(std::string_view s, std::string_view suffix)
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

// The sync server's rules for a segment of a Realm path (see
// valid_virt_path_segment() in server_dir.cpp), without the '"' it also allows.
bool is_valid_path_segment(std::string_view segment)
{
    if (segment.empty() || segment.front() == '.')
        return false;
    if (ends_with(segment, ".realm") || ends_with(segment, ".realm.lock") ||
        ends_with(segment, ".realm.management") || ends_with(segment, ".realm.state"))
        return false;
    for (char c : segment) {
        if (!is_name_char(c))
            return false;
    }
    return true;
}

constexpr const char* g_invalid_app_id = "Invalid app id (use 1-64 characters from A-Z a-z 0-9 . _ -, not starting "
                                         "with '.' and not ending with '.realm')";

// Writes `text` to `file`, replacing it atomically. The file is created
// readable and writable by the owner only.
void write_file_atomically(const std::string& file, const std::string& text)
{
    std::string tmp = file + ".tmp";
#ifdef _WIN32
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text;
        out.flush();
        if (!out)
            throw std::runtime_error("Cannot write " + tmp);
    }
    std::filesystem::rename(tmp, file); // replaces an existing file
#else
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        throw std::runtime_error("Cannot write " + tmp);
    ::fchmod(fd, 0600); // in case the temporary file already existed
    std::size_t written = 0;
    while (written < text.size()) {
        ssize_t n = ::write(fd, text.data() + written, text.size() - written);
        if (n <= 0) {
            ::close(fd);
            ::unlink(tmp.c_str());
            throw std::runtime_error("Cannot write " + tmp);
        }
        written += std::size_t(n);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) {
        ::unlink(tmp.c_str());
        throw std::runtime_error("Cannot write " + tmp);
    }
    if (::rename(tmp.c_str(), file.c_str()) != 0) {
        ::unlink(tmp.c_str());
        throw std::runtime_error("Cannot replace " + file);
    }
#endif
}

} // unnamed namespace


// ---------------------------------------------------------------------------
// Passwords

std::string token_issuer::hash_password(std::string_view password, const ScryptParams& params)
{
    if (password.size() > g_max_password_size)
        throw InvalidInput("Password too long");
    unsigned log2_N = 0;
    while ((std::uint64_t(1) << log2_N) < params.N)
        ++log2_N;
    if ((std::uint64_t(1) << log2_N) != params.N || log2_N < g_min_log2_N || log2_N > g_max_log2_N || params.r == 0 ||
        params.p == 0)
        throw InvalidInput("Invalid scrypt parameters");

    unsigned char salt[g_salt_size];
    if (RAND_bytes(salt, int(sizeof salt)) != 1)
        throw CryptoError("Could not generate a random salt");
    unsigned char hash[g_hash_size];
    if (!scrypt(password, salt, sizeof salt, params.N, params.r, params.p, hash, sizeof hash))
        throw CryptoError("scrypt failed");

    std::ostringstream out;
    out << "scrypt$" << log2_N << '$' << params.r << '$' << params.p << '$' << base64(salt, sizeof salt) << '$'
        << base64(hash, sizeof hash);
    return out.str();
}


bool token_issuer::verify_password(std::string_view password, std::string_view encoded_hash)
{
    if (password.size() > g_max_password_size)
        return false;
    auto parts = split(encoded_hash, '$');
    if (parts.size() != 6 || parts[0] != "scrypt")
        return false;
    auto log2_N = parse_uint(parts[1], g_max_log2_N);
    auto r = parse_uint(parts[2], 1024);
    auto p = parse_uint(parts[3], 1024);
    if (!log2_N || *log2_N < g_min_log2_N || !r || *r == 0 || !p || *p == 0)
        return false;
    std::uint64_t N = std::uint64_t(1) << *log2_N;
    if (scrypt_memory(N, *r, *p) > g_max_scrypt_memory)
        return false;
    auto salt = util::base64_decode_to_vector(parts[4]);
    auto expected = util::base64_decode_to_vector(parts[5]);
    if (!salt || salt->empty() || !expected || expected->size() != g_hash_size)
        return false;

    unsigned char actual[g_hash_size];
    if (!scrypt(password, reinterpret_cast<const unsigned char*>(salt->data()), salt->size(), N, *r, *p, actual,
                sizeof actual))
        return false;
    return CRYPTO_memcmp(actual, expected->data(), g_hash_size) == 0;
}


// ---------------------------------------------------------------------------
// Validation

bool token_issuer::is_valid_username(std::string_view name)
{
    return name.size() <= 64 && is_valid_path_segment(name);
}

bool token_issuer::is_valid_app_id(std::string_view app_id)
{
    return app_id.size() <= 64 && is_valid_path_segment(app_id);
}

bool token_issuer::is_valid_app_path(std::string_view path)
{
    return path.size() >= 2 && path[0] == '/' && is_valid_app_id(path.substr(1));
}

bool token_issuer::is_acceptable_new_password(std::string_view password)
{
    return password.size() >= 8 && password.size() <= g_max_password_size;
}

bool token_issuer::is_valid_access(const std::vector<std::string>& access)
{
    if (access.empty() || access.size() > 2)
        return false;
    for (auto& a : access) {
        if (a != "download" && a != "upload")
            return false;
    }
    return !(access.size() == 2 && access[0] == access[1]);
}

bool token_issuer::is_valid_realm_access(const std::vector<std::string>& access)
{
    return access.empty() || is_valid_access(access);
}


// ---------------------------------------------------------------------------
// User store

const std::vector<std::string>* UserRecord::access_to(std::string_view app_id) const
{
    auto i = apps.find(app_id);
    if (i == apps.end())
        i = apps.find(g_all_apps);
    return i == apps.end() ? nullptr : &i->second;
}


std::size_t token_issuer::realm_grants_size(const UserRecord& user)
{
    std::size_t size = 0;
    for (auto& [app_id, grants] : user.realms) {
        for (auto& [partition, access] : grants)
            size += partition.size() + 100;
    }
    return size;
}


UserStore UserStore::load(const std::string& file)
{
    UserStore store;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        if (std::FILE* f = std::fopen(file.c_str(), "r")) {
            // Exists but could not be opened as a stream.
            std::fclose(f);
            throw InvalidInput("Cannot read user file: " + file);
        }
        return store; // no file yet
    }
    nlohmann::json doc;
    try {
        in >> doc;
        // Version 1 is version 2 without grants of particular Realms
        const int version = doc.is_object() ? doc.value("version", 0) : 0;
        if ((version != 1 && version != 2) || !doc.contains("users") || !doc["users"].is_object())
            throw InvalidInput("Unsupported user file format");
        for (auto& [name, entry] : doc["users"].items()) {
            if (!is_valid_username(name))
                throw InvalidInput("Invalid username in user file: " + name);
            // Unknown fields are refused rather than ignored, so that a mistyped one is noticed
            if (!entry.is_object())
                throw InvalidInput("Invalid entry in user file");
            for (auto& field : entry.items()) {
                if (field.key() != "password" && field.key() != "apps" && (field.key() != "realms" || version < 2))
                    throw InvalidInput("Unknown field '" + field.key() + "' in user file");
            }
            UserRecord rec;
            rec.password_hash = entry.at("password").get<std::string>();
            if (rec.password_hash.rfind("scrypt$", 0) != 0)
                throw InvalidInput("Invalid entry in user file");
            // value() returns a copy, which must outlive the loop over its items
            const auto apps = entry.value("apps", nlohmann::json::object());
            for (auto& [app_id, access] : apps.items()) {
                auto list = access.get<std::vector<std::string>>();
                if ((app_id != g_all_apps && !is_valid_app_id(app_id)) || !is_valid_access(list))
                    throw InvalidInput("Invalid entry in user file");
                rec.apps.emplace(app_id, std::move(list));
            }
            const auto realms = entry.value("realms", nlohmann::json::object());
            for (auto& [app_id, grants] : realms.items()) {
                if ((app_id != g_all_apps && !is_valid_app_id(app_id)) || !grants.is_object())
                    throw InvalidInput("Invalid entry in user file");
                for (auto& [partition, access] : grants.items()) {
                    auto list = access.get<std::vector<std::string>>();
                    if (!SyncConfig::is_valid_partition(partition) || !is_valid_realm_access(list))
                        throw InvalidInput("Invalid entry in user file");
                    rec.realms[app_id].emplace(partition, std::move(list));
                }
            }
            if (realm_grants_size(rec) > g_max_realm_grants_size)
                throw InvalidInput("Too many Realms granted to user " + name + " in user file");
            store.m_users.emplace(name, std::move(rec));
        }
        const auto apps = doc.value("apps", nlohmann::json::object());
        for (auto& [app_id, entry] : apps.items()) {
            auto path = entry.at("path").get<std::string>();
            if (!is_valid_app_id(app_id) || !is_valid_app_path(path))
                throw InvalidInput("Invalid app in user file (an app's path is one segment, like /notes): " + app_id);
            store.m_app_paths.emplace(app_id, std::move(path));
        }
    }
    catch (const nlohmann::json::exception& e) {
        throw InvalidInput("Malformed user file: " + file + ": " + e.what());
    }
    return store;
}


void UserStore::save(const std::string& file) const
{
    nlohmann::json users = nlohmann::json::object();
    for (auto& [name, rec] : m_users) {
        nlohmann::json apps = nlohmann::json::object();
        for (auto& [app_id, access] : rec.apps)
            apps[app_id] = access;
        nlohmann::json entry = {{"password", rec.password_hash}, {"apps", std::move(apps)}};
        if (!rec.realms.empty()) {
            nlohmann::json realms = nlohmann::json::object();
            for (auto& [app_id, grants] : rec.realms) {
                nlohmann::json partitions = nlohmann::json::object();
                for (auto& [partition, access] : grants)
                    partitions[partition] = access;
                realms[app_id] = std::move(partitions);
            }
            entry["realms"] = std::move(realms);
        }
        users[name] = std::move(entry);
    }
    nlohmann::json doc = {{"version", 2}, {"users", std::move(users)}};
    if (!m_app_paths.empty()) {
        nlohmann::json apps = nlohmann::json::object();
        for (auto& [app_id, path] : m_app_paths)
            apps[app_id] = {{"path", path}};
        doc["apps"] = std::move(apps);
    }
    write_file_atomically(file, doc.dump(2) + "\n"); // Throws
}


void UserStore::set_password(std::string_view name, std::string_view password, const ScryptParams& params)
{
    if (!is_valid_username(name))
        throw InvalidInput("Invalid username (use 1-64 characters from A-Z a-z 0-9 . _ -, not starting with "
                           "'.' and not ending with '.realm')");
    if (!is_acceptable_new_password(password))
        throw InvalidInput("Password must be between 8 and 1024 bytes");

    auto i = m_users.find(name);
    // A user's name names their private Realm's file, and on a case-insensitive
    // filesystem names that differ only by case name the same file.
    if (i == m_users.end()) {
        if (const std::string* twin = find_case_twin(name))
            throw InvalidInput("Username differs only by case from the existing user '" + *twin + "'");
    }
    std::string hash = hash_password(password, params);
    if (i == m_users.end())
        i = m_users.emplace(std::string(name), UserRecord{}).first;
    i->second.password_hash = std::move(hash);
}


void UserStore::grant(std::string_view name, std::string_view app_id, std::vector<std::string> access)
{
    auto i = m_users.find(name);
    if (i == m_users.end())
        throw InvalidInput("No such user");
    if (app_id != g_all_apps && !is_valid_app_id(app_id))
        throw InvalidInput(g_invalid_app_id);
    if (!is_valid_access(access))
        throw InvalidInput("Access must be 'download', 'upload', or both");
    refuse_app_case_twin(app_id);
    i->second.apps.insert_or_assign(std::string(app_id), std::move(access));
}


bool UserStore::revoke(std::string_view name, std::string_view app_id)
{
    auto i = m_users.find(name);
    if (i == m_users.end())
        throw InvalidInput("No such user");
    auto j = i->second.apps.find(app_id);
    if (j == i->second.apps.end())
        return false;
    i->second.apps.erase(j);
    return true;
}


void UserStore::grant_realm(std::string_view name, std::string_view app_id, std::string_view partition,
                            std::vector<std::string> access)
{
    auto i = m_users.find(name);
    if (i == m_users.end())
        throw InvalidInput("No such user");
    if (app_id != g_all_apps && !is_valid_app_id(app_id))
        throw InvalidInput(g_invalid_app_id);
    if (!SyncConfig::is_valid_partition(partition))
        throw InvalidInput("Invalid partition (use one or more segments separated by '/', of characters from "
                           "A-Z a-z 0-9 . _ -, not starting with '.' and not ending with '.realm'; at most 128 "
                           "characters in all)");
    if (!is_valid_realm_access(access))
        throw InvalidInput("Access must be 'download', 'upload', both, or none");
    refuse_app_case_twin(app_id);
    // The sync server compares Realm paths in lower case, so the two would be
    // grants of the same Realm
    if (auto j = i->second.realms.find(app_id); j != i->second.realms.end()) {
        for (auto& [other, other_access] : j->second) {
            if (other != partition && util::equal_ignoring_ascii_case(other, partition))
                throw InvalidInput("Partition differs only by case from the user's grant of '" + other + "'");
        }
    }
    // A copy, so that a refused grant changes nothing
    UserRecord user = i->second;
    user.realms[std::string(app_id)].insert_or_assign(std::string(partition), std::move(access));
    if (realm_grants_size(user) > g_max_realm_grants_size)
        throw InvalidInput("Too many Realms granted to the user: their access tokens would be too large for the "
                           "sync server");
    i->second = std::move(user);
}


bool UserStore::revoke_realm(std::string_view name, std::string_view app_id, std::string_view partition)
{
    auto i = m_users.find(name);
    if (i == m_users.end())
        throw InvalidInput("No such user");
    auto j = i->second.realms.find(app_id);
    if (j == i->second.realms.end())
        return false;
    auto k = j->second.find(partition);
    if (k == j->second.end())
        return false;
    j->second.erase(k);
    if (j->second.empty())
        i->second.realms.erase(j);
    return true;
}


std::optional<TokenScope> UserStore::scope_for(std::string_view name, std::string_view app_id) const
{
    const UserRecord* user = find(name);
    if (!user)
        return std::nullopt;
    // An app whose id differs only by case from another's would have the
    // other's Realms, as the sync server compares Realm paths in lower case.
    // Refused, as a grant of the other app could refuse one of them.
    if (find_app_case_twin(app_id))
        return std::nullopt;
    TokenScope scope;
    // In lower case, like the paths the sync server compares them with
    scope.path = util::to_lower_ascii(app_path(app_id));
    bool may_use_app = false;
    if (const std::vector<std::string>* access = user->access_to(app_id)) {
        scope.access = *access;
        may_use_app = !access->empty();
        // The user's private Realm, and no one else's. Not when another user's
        // name differs only by case, as on a case-insensitive filesystem the
        // two would share one file.
        std::string private_realms = scope.path + "/" + std::string(g_private_realms);
        if (!find_case_twin(name))
            scope.realms.insert_or_assign(private_realms + "/" + util::to_lower_ascii(name), *access);
        scope.realms.insert_or_assign(std::move(private_realms), std::vector<std::string>{});
    }
    // The app's own grants take precedence over those for every app
    for (std::string_view key : {g_all_apps, app_id}) {
        auto i = user->realms.find(key);
        if (i == user->realms.end())
            continue;
        // grant_realm() refuses partitions of one app that differ only by
        // case, but a users file may have been written by hand. They would be
        // grants of the same Realm, which is then refused.
        UserRecord::Grants grants;
        for (auto& [partition, access] : i->second) {
            auto [j, inserted] = grants.emplace(scope.path + "/" + util::to_lower_ascii(partition), access);
            if (!inserted)
                j->second.clear();
        }
        for (auto& [path, access] : grants)
            scope.realms.insert_or_assign(path, std::move(access));
    }
    // Only once all grants are in: a Realm granted for every app may be
    // refused by the app's own grant for it
    if (!may_use_app) {
        may_use_app = std::any_of(scope.realms.begin(), scope.realms.end(), [](auto& rule) {
            return !rule.second.empty();
        });
    }
    if (!may_use_app)
        return std::nullopt;
    return scope;
}


void UserStore::map_app(std::string_view app_id, std::string_view path)
{
    if (!is_valid_app_id(app_id))
        throw InvalidInput(g_invalid_app_id);
    if (!is_valid_app_path(path))
        throw InvalidInput("Invalid app path: use '/' and 1-64 characters from A-Z a-z 0-9 . _ -, e.g. /notes "
                           "(the app's Realms are below it)");
    refuse_app_case_twin(app_id);
    // The sync server compares Realm paths in lower case, so "/Notes" is "/notes"
    m_app_paths.insert_or_assign(std::string(app_id), util::to_lower_ascii(path));
}


bool UserStore::unmap_app(std::string_view app_id)
{
    auto i = m_app_paths.find(app_id);
    if (i == m_app_paths.end())
        return false;
    m_app_paths.erase(i);
    return true;
}


std::string UserStore::app_path(std::string_view app_id) const
{
    auto i = m_app_paths.find(app_id);
    if (i != m_app_paths.end())
        return i->second;
    return "/" + std::string(app_id);
}


bool UserStore::remove_user(std::string_view name)
{
    auto i = m_users.find(name);
    if (i == m_users.end())
        return false;
    m_users.erase(i);
    return true;
}


const UserRecord* UserStore::find(std::string_view name) const
{
    auto i = m_users.find(name);
    return i == m_users.end() ? nullptr : &i->second;
}


const std::string* UserStore::find_case_twin(std::string_view name) const
{
    for (auto& [other, rec] : m_users) {
        if (other != name && util::equal_ignoring_ascii_case(other, name))
            return &other;
    }
    return nullptr;
}


const std::string* UserStore::find_app_case_twin(std::string_view app_id) const
{
    auto is_twin = [&](const std::string& other) {
        return other != app_id && other != g_all_apps && util::equal_ignoring_ascii_case(other, app_id);
    };
    for (auto& [other, path] : m_app_paths) {
        if (is_twin(other))
            return &other;
    }
    for (auto& [name, rec] : m_users) {
        for (auto& [other, access] : rec.apps) {
            if (is_twin(other))
                return &other;
        }
        for (auto& [other, grants] : rec.realms) {
            if (is_twin(other))
                return &other;
        }
    }
    return nullptr;
}


void UserStore::refuse_app_case_twin(std::string_view app_id) const
{
    if (const std::string* twin = find_app_case_twin(app_id))
        throw InvalidInput("App id differs only by case from the app '" + *twin + "'");
}


// ---------------------------------------------------------------------------
// Tokens

namespace {

constexpr std::size_t g_max_token_size = 8192;

std::int64_t to_seconds(std::chrono::system_clock::time_point t)
{
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

std::string sign_jwt(const PKey& key, const nlohmann::json& claims)
{
    nlohmann::json header = {{"alg", "RS256"}, {"typ", "JWT"}};
    std::string signing_input = base64url(header.dump()) + "." + base64url(claims.dump());
    util::Buffer<unsigned char> signature;
    key.sign(BinaryData{signing_input.data(), signing_input.size()}, signature); // Throws
    return signing_input + "." +
           base64url(std::string_view(reinterpret_cast<const char*>(signature.data()), signature.size()));
}

std::string random_id()
{
    unsigned char bytes[16];
    if (RAND_bytes(bytes, int(sizeof bytes)) != 1)
        throw CryptoError("Could not generate a random token id");
    return base64url(std::string_view(reinterpret_cast<const char*>(bytes), sizeof bytes));
}

} // unnamed namespace


std::string token_issuer::issue_token(const PKey& private_key, std::string_view username, std::string_view app_id,
                                      const TokenScope& scope, std::chrono::system_clock::time_point now,
                                      std::chrono::seconds ttl)
{
    auto iat = to_seconds(now);
    nlohmann::json claims = {{"token_use", "access"},         {"sub", std::string(username)},
                             {"app_id", std::string(app_id)}, {"path", scope.path},
                             {"access", scope.access},        {"iat", iat},
                             {"exp", iat + ttl.count()}};
    if (!scope.realms.empty()) {
        nlohmann::json realms = nlohmann::json::object();
        for (auto& [path, access] : scope.realms)
            realms[path] = access;
        claims["realms"] = std::move(realms);
    }
    return sign_jwt(private_key, claims); // Throws
}


std::string token_issuer::credential_fingerprint(const UserRecord& user)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (EVP_Digest(user.password_hash.data(), user.password_hash.size(), digest, &size, EVP_sha256(), nullptr) != 1 ||
        size < 16)
        throw CryptoError("SHA-256 failed");
    // 128 bits are plenty to tell passwords apart.
    return base64url(std::string_view(reinterpret_cast<const char*>(digest), 16));
}


std::string token_issuer::issue_refresh_token(const PKey& private_key, std::string_view username,
                                              std::string_view app_id, const UserRecord& user,
                                              std::chrono::system_clock::time_point now, std::chrono::seconds ttl)
{
    auto iat = to_seconds(now);
    nlohmann::json claims = {
        {"token_use", "refresh"},  {"sub", std::string(username)},         {"app_id", std::string(app_id)},
        {"jti", random_id()},      {"cred", credential_fingerprint(user)}, {"iat", iat},
        {"exp", iat + ttl.count()}};
    return sign_jwt(private_key, claims); // Throws
}


std::optional<RefreshTokenClaims> token_issuer::verify_refresh_token(const PKey& key, std::string_view token,
                                                                     std::chrono::system_clock::time_point now)
{
    if (token.size() > g_max_token_size)
        return std::nullopt;
    auto parts = split(token, '.');
    if (parts.size() != 3 || parts[0].empty() || parts[1].empty() || parts[2].empty())
        return std::nullopt;
    auto signature = util::base64_decode_to_vector(parts[2]);
    if (!signature || signature->empty())
        return std::nullopt;
    std::string_view signing_input = token.substr(0, parts[0].size() + 1 + parts[1].size());
    try {
        if (!key.verify(BinaryData{signing_input.data(), signing_input.size()},
                        BinaryData{signature->data(), signature->size()}))
            return std::nullopt;
        auto payload = util::base64_decode_to_vector(parts[1]);
        if (!payload)
            return std::nullopt;
        auto claims = nlohmann::json::parse(payload->begin(), payload->end());
        if (!claims.is_object() || claims.value("token_use", "") != "refresh")
            return std::nullopt;
        RefreshTokenClaims result;
        result.username = claims.at("sub").get<std::string>();
        result.app_id = claims.at("app_id").get<std::string>();
        result.id = claims.at("jti").get<std::string>();
        result.credential = claims.at("cred").get<std::string>();
        result.expires = claims.at("exp").get<std::int64_t>();
        if (!is_valid_username(result.username) || !is_valid_app_id(result.app_id) || result.id.empty() ||
            result.credential.empty())
            return std::nullopt;
        if (to_seconds(now) >= result.expires)
            return std::nullopt;
        return result;
    }
    catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
    catch (const CryptoError&) {
        return std::nullopt;
    }
}


std::string token_issuer::sync_route_from_url(std::string_view url)
{
    std::string_view rest;
    if (url.rfind("wss://", 0) == 0)
        rest = url.substr(6);
    else if (url.rfind("ws://", 0) == 0)
        rest = url.substr(5);
    else
        throw InvalidInput("The sync server URL must start with ws:// or wss://");
    for (char c : url) {
        auto u = static_cast<unsigned char>(c);
        if (u <= ' ' || u >= 0x7f || c == '"' || c == '\\')
            throw InvalidInput("The sync server URL contains invalid characters");
    }
    auto slash = rest.find('/');
    if (rest.substr(0, slash).empty())
        throw InvalidInput("The sync server URL has no host");
    std::string route(url);
    if (slash == std::string_view::npos)
        route += "/realm-sync";
    return route;
}


// ---------------------------------------------------------------------------
// HTTP service

namespace {

constexpr std::size_t g_max_connections = 128;
constexpr std::chrono::seconds g_connection_timeout{10};

bool is_loopback(const network::Endpoint& endpoint)
{
    std::string addr = util::to_string(endpoint.address());
    return addr.rfind("127.", 0) == 0 || addr == "::1";
}

// Identifies a version of a file, to notice when it has been replaced.
struct FileStamp {
    std::filesystem::file_time_type mtime;
    std::uintmax_t size;

    bool operator==(const FileStamp& other) const
    {
        return mtime == other.mtime && size == other.size;
    }
};

std::optional<FileStamp> stamp_of(const std::string& file)
{
    std::error_code ec;
    auto mtime = std::filesystem::last_write_time(file, ec);
    if (ec)
        return std::nullopt;
    auto size = std::filesystem::file_size(file, ec);
    if (ec)
        return std::nullopt;
    return FileStamp{mtime, size};
}

// The token from an "Authorization: Bearer <token>" header, if any.
std::optional<std::string_view> bearer_token(const HTTPRequest& request)
{
    auto header = request.headers.find("Authorization");
    if (header == request.headers.end())
        return std::nullopt;
    std::string_view value = header->second;
    constexpr std::string_view scheme = "bearer ";
    if (value.size() <= scheme.size())
        return std::nullopt;
    for (std::size_t i = 0; i < scheme.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[i])) != scheme[i])
            return std::nullopt;
    }
    value.remove_prefix(scheme.size());
    while (!value.empty() && value.front() == ' ')
        value.remove_prefix(1);
    while (!value.empty() && value.back() == ' ')
        value.remove_suffix(1);
    if (value.empty())
        return std::nullopt;
    return value;
}

// Revoked refresh tokens: token id -> expiry (seconds since the epoch).
using RevocationList = std::map<std::string, std::int64_t, std::less<>>;

RevocationList load_revocations(const std::string& file)
{
    RevocationList revoked;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        if (std::filesystem::exists(file))
            throw InvalidInput("Cannot read revocation file: " + file);
        return revoked; // no file yet
    }
    try {
        nlohmann::json doc;
        in >> doc;
        if (!doc.is_object() || doc.value("version", 0) != 1 || !doc.contains("revoked") ||
            !doc["revoked"].is_object())
            throw InvalidInput("Unsupported revocation file format: " + file);
        for (auto& [id, expires] : doc["revoked"].items())
            revoked.emplace(id, expires.get<std::int64_t>());
    }
    catch (const nlohmann::json::exception&) {
        // Starting without the list would make revoked tokens valid again.
        throw InvalidInput("Malformed revocation file: " + file);
    }
    return revoked;
}

void save_revocations(const std::string& file, const RevocationList& revoked)
{
    nlohmann::json entries = nlohmann::json::object();
    for (auto& [id, expires] : revoked)
        entries[id] = expires;
    nlohmann::json doc = {{"version", 1}, {"revoked", std::move(entries)}};
    write_file_atomically(file, doc.dump(1) + "\n"); // Throws
}

} // unnamed namespace


struct TokenService::Impl {
    class Connection;

    Impl(UserStore users, PKey key, Config config)
        : m_users(std::move(users))
        , m_key(std::move(key))
        , m_config(std::move(config))
        , m_logger(m_config.logger ? m_config.logger : std::make_shared<util::StderrLogger>())
        , m_acceptor(m_service)
    {
        if (!m_key.can_sign())
            throw InvalidInput("The token service needs a private key");
        // Unknown users and locked-out users are checked against this hash, so
        // that their response takes as long as a real password check.
        m_dummy_hash = hash_password("dummy password for timing equalisation");
        if (!m_config.users_file.empty())
            m_users_stamp = stamp_of(m_config.users_file);
        if (!m_config.revocation_file.empty())
            m_revoked = load_revocations(m_config.revocation_file); // Throws
    }

    void start();
    void initiate_accept();
    void handle_request(Connection&, const HTTPRequest&);
    void handle_login(Connection&, const HTTPRequest&);
    void handle_refresh(Connection&, const HTTPRequest&);
    void handle_revoke(Connection&, const HTTPRequest&);
    void handle_location(Connection&);
    void respond_app_not_granted(Connection&);
    void remove_connection(std::int_fast64_t id);
    void reload_users_if_changed();
    void warn_about_case_twins();
    void revoke(const RefreshTokenClaims&);

    std::chrono::system_clock::time_point now() const
    {
        return m_config.clock ? m_config.clock->now() : std::chrono::system_clock::now();
    }

    struct Tokens {
        std::string access_token;
        std::string refresh_token;
    };
    enum class LoginRefused { bad_credentials, app_not_granted };

    // Checks the credentials and the user's grant for `app_id`, and returns
    // new tokens, or why the login was refused.
    std::variant<Tokens, LoginRefused> login(const std::string& username, const std::string& password,
                                             const std::string& app_id);

    UserStore m_users;
    PKey m_key;
    Config m_config;
    std::shared_ptr<util::Logger> m_logger;
    std::string m_dummy_hash;
    std::optional<FileStamp> m_users_stamp;
    RevocationList m_revoked;

    network::Service m_service;
    network::Acceptor m_acceptor;
    std::unique_ptr<network::ssl::Context> m_ssl_context;
    std::map<std::int_fast64_t, std::unique_ptr<Connection>> m_connections;
    std::unique_ptr<Connection> m_next_connection;
    std::int_fast64_t m_next_id = 0;

    struct LoginFailures {
        unsigned count = 0;
        std::chrono::system_clock::time_point locked_until;
    };
    std::map<std::string, LoginFailures, std::less<>> m_failures; // only for existing users
};


class TokenService::Impl::Connection {
public:
    Connection(Impl& service, std::int_fast64_t id)
        : m_service(service)
        , m_id(id)
        , m_socket(service.m_service)
        , m_timer(service.m_service)
        , m_http(*this, service.m_logger)
    {
        if (service.m_ssl_context)
            m_ssl = std::make_unique<network::ssl::Stream>(m_socket, *service.m_ssl_context,
                                                           network::ssl::Stream::server);
    }

    network::Socket& socket() noexcept
    {
        return m_socket;
    }

    void initiate()
    {
        m_timer.async_wait(g_connection_timeout, [this](Status status) {
            if (status.is_ok())
                close();
        });
        if (m_ssl) {
            m_ssl->async_handshake([this](std::error_code ec) {
                if (ec == util::error::operation_aborted)
                    return;
                if (ec) {
                    close();
                    return;
                }
                receive();
            });
        }
        else {
            receive();
        }
    }

    // Sends the response and closes the connection. Without a body (for 204
    // No Content), no Content-Type or Content-Length is sent.
    void respond(HTTPStatus status, std::optional<nlohmann::json> body = std::nullopt)
    {
        HTTPResponse response;
        response.status = status;
        response.headers["Cache-Control"] = "no-store";
        response.headers["Connection"] = "close";
        if (body) {
            response.headers["Content-Type"] = "application/json";
            response.body = body->dump();
            response.headers["Content-Length"] = util::to_string(response.body->size());
        }
        m_http.async_send_response(response, [this](std::error_code ec) {
            if (ec != util::error::operation_aborted)
                close();
        });
    }

    // Used by HTTPServer
    template <class H>
    void async_write(const char* data, std::size_t size, H handler)
    {
        if (m_ssl)
            m_ssl->async_write(data, size, std::move(handler));
        else
            m_socket.async_write(data, size, std::move(handler));
    }
    template <class H>
    void async_read(char* buffer, std::size_t size, H handler)
    {
        if (m_ssl)
            m_ssl->async_read(buffer, size, m_read_ahead, std::move(handler));
        else
            m_socket.async_read(buffer, size, m_read_ahead, std::move(handler));
    }
    template <class H>
    void async_read_until(char* buffer, std::size_t size, char delim, H handler)
    {
        if (m_ssl)
            m_ssl->async_read_until(buffer, size, delim, m_read_ahead, std::move(handler));
        else
            m_socket.async_read_until(buffer, size, delim, m_read_ahead, std::move(handler));
    }

private:
    void receive()
    {
        m_http.async_receive_request([this](HTTPRequest request, std::error_code ec) {
            if (ec == util::error::operation_aborted)
                return;
            if (ec) {
                if (ec.category() == make_error_code(HTTPParserError::BadRequest).category()) {
                    // Malformed or oversized request
                    respond(HTTPStatus::BadRequest, nlohmann::json{{"error", "invalid_request"}});
                }
                else {
                    close(); // connection closed or failed
                }
                return;
            }
            m_service.handle_request(*this, request);
        });
    }

    void close()
    {
        if (m_closing)
            return;
        m_closing = true;
        // Destroy the connection outside of any of its own handlers.
        m_service.m_service.post([&service = m_service, id = m_id](Status) {
            service.remove_connection(id);
        });
    }

    Impl& m_service;
    const std::int_fast64_t m_id;
    network::Socket m_socket;
    network::DeadlineTimer m_timer;
    network::ReadAheadBuffer m_read_ahead;
    std::unique_ptr<network::ssl::Stream> m_ssl;
    HTTPServer<Connection> m_http;
    bool m_closing = false;
};


void TokenService::Impl::start()
{
    if (!m_config.tls_certificate_path.empty() || !m_config.tls_private_key_path.empty()) {
        m_ssl_context = std::make_unique<network::ssl::Context>();
        m_ssl_context->use_certificate_chain_file(m_config.tls_certificate_path); // Throws
        m_ssl_context->use_private_key_file(m_config.tls_private_key_path);       // Throws
    }

    network::Resolver resolver{m_service};
    network::Resolver::Query query(m_config.listen_address, m_config.listen_port,
                                   network::Resolver::Query::passive | network::Resolver::Query::address_configured);
    network::Endpoint::List endpoints = resolver.resolve(query); // Throws
    if (endpoints.begin() == endpoints.end())
        throw std::runtime_error("Could not resolve listen address");
    const network::Endpoint& endpoint = *endpoints.begin();

    if (!m_ssl_context && !m_config.allow_insecure_http && !is_loopback(endpoint)) {
        throw InvalidInput("Refusing to accept passwords over plain HTTP on a non-loopback address. "
                           "Configure TLS, listen on a loopback address behind a TLS proxy, or set "
                           "allow_insecure_http.");
    }

    m_acceptor.open(endpoint.protocol());                            // Throws
    m_acceptor.set_option(network::SocketBase::reuse_address(true)); // Throws
    m_acceptor.bind(endpoint);                                       // Throws
    m_acceptor.listen();                                             // Throws
    auto local = m_acceptor.local_endpoint();
    m_logger->info("Token service listening on %1:%2 (%3)", local.address(), local.port(),
                   m_ssl_context ? "HTTPS" : "plain HTTP");
    m_logger->info("Users: %1, access token lifetime: %2 s, refresh token lifetime: %3 s", m_users.users().size(),
                   m_config.token_ttl.count(), m_config.refresh_token_ttl.count());
    warn_about_case_twins();
    if (m_config.sync_route.empty())
        m_logger->warn("No sync server URL configured, so GET /location answers 404");
    else
        m_logger->info("Sync server: %1", m_config.sync_route);
    initiate_accept();
}


void TokenService::Impl::initiate_accept()
{
    m_next_connection = std::make_unique<Connection>(*this, ++m_next_id);
    m_acceptor.async_accept(m_next_connection->socket(), [this](std::error_code ec) {
        if (ec == util::error::operation_aborted)
            return;
        if (!ec) {
            if (m_connections.size() >= g_max_connections) {
                m_logger->warn("Too many connections, dropping new connection");
                m_next_connection.reset(); // closes the socket
            }
            else {
                Connection& conn = *m_next_connection;
                m_connections.emplace(m_next_id, std::move(m_next_connection));
                conn.initiate();
            }
        }
        initiate_accept();
    });
}


void TokenService::Impl::remove_connection(std::int_fast64_t id)
{
    m_connections.erase(id);
}


void TokenService::Impl::warn_about_case_twins()
{
    std::set<std::string> apps;
    for (auto& [name, rec] : m_users.users()) {
        const std::string* twin = m_users.find_case_twin(name);
        if (twin && name < *twin)
            m_logger->warn("Users '%1' and '%2' differ only by case, so neither gets a private Realm. Remove "
                           "one of them.",
                           name, *twin);
        for (auto& [app_id, access] : rec.apps)
            apps.insert(app_id);
        for (auto& [app_id, grants] : rec.realms) {
            apps.insert(app_id);
            for (auto i = grants.begin(); i != grants.end(); ++i) {
                for (auto j = std::next(i); j != grants.end(); ++j) {
                    if (util::equal_ignoring_ascii_case(i->first, j->first))
                        m_logger->warn("User '%1' has grants of '%2' and '%3' in '%4', which differ only by case, "
                                       "so the Realm is refused. Revoke one of them.",
                                       name, i->first, j->first, app_id);
                }
            }
        }
    }
    for (auto& [app_id, path] : m_users.app_paths())
        apps.insert(app_id);
    for (const std::string& app_id : apps) {
        const std::string* twin = m_users.find_app_case_twin(app_id);
        if (twin && app_id < *twin)
            m_logger->warn("Apps '%1' and '%2' differ only by case, so no one may log in to either. Revoke the "
                           "grants of one of them.",
                           app_id, *twin);
    }
}


void TokenService::Impl::reload_users_if_changed()
{
    if (m_config.users_file.empty())
        return;
    auto stamp = stamp_of(m_config.users_file);
    if (stamp == m_users_stamp)
        return;
    // Remember the new version even if it cannot be loaded, so that a broken
    // file is reported once, and loaded as soon as it is fixed.
    m_users_stamp = stamp;
    try {
        m_users = UserStore::load(m_config.users_file); // Throws
        m_logger->info("Reloaded users from %1 (%2 users)", m_config.users_file, m_users.users().size());
        warn_about_case_twins();
    }
    catch (const std::exception& e) {
        m_logger->error("Could not reload users, keeping the previous ones: %1", e.what());
    }
}


void TokenService::Impl::revoke(const RefreshTokenClaims& claims)
{
    auto now = to_seconds(this->now());
    for (auto i = m_revoked.begin(); i != m_revoked.end();) {
        if (i->second <= now)
            i = m_revoked.erase(i);
        else
            ++i;
    }
    m_revoked.insert_or_assign(claims.id, claims.expires);
    if (m_config.revocation_file.empty())
        return;
    try {
        save_revocations(m_config.revocation_file, m_revoked); // Throws
    }
    catch (const std::exception& e) {
        // Still revoked until the service restarts.
        m_logger->error("Could not save revoked refresh tokens: %1", e.what());
    }
}


std::variant<TokenService::Impl::Tokens, TokenService::Impl::LoginRefused>
TokenService::Impl::login(const std::string& username, const std::string& password, const std::string& app_id)
{
    auto now = this->now();
    const UserRecord* user = m_users.find(username);
    LoginFailures* failures = nullptr;
    bool locked = false;
    if (user) {
        failures = &m_failures[username];
        locked = failures->locked_until > now;
    }

    if (!user || locked) {
        // Same cost as a real check, so the response time does not reveal
        // whether the user exists or is locked out.
        verify_password(password, m_dummy_hash);
        if (locked)
            m_logger->info("Login rejected: account temporarily locked");
        else
            m_logger->info("Login failed");
        return LoginRefused::bad_credentials;
    }

    if (!verify_password(password, user->password_hash)) {
        if (++failures->count >= m_config.max_failed_logins) {
            failures->count = 0;
            failures->locked_until = now + m_config.lockout_duration;
            m_logger->warn("Too many failed logins, locking account for %1 s", m_config.lockout_duration.count());
        }
        m_logger->info("Login failed");
        return LoginRefused::bad_credentials;
    }

    m_failures.erase(username);
    std::optional<TokenScope> scope = m_users.scope_for(username, app_id);
    if (!scope) {
        m_logger->info("Login refused: the user has been granted neither app '%1' nor any of its Realms", app_id);
        return LoginRefused::app_not_granted;
    }
    Tokens tokens;
    tokens.access_token = issue_token(m_key, username, app_id, *scope, now, m_config.token_ttl); // Throws
    tokens.refresh_token =
        issue_refresh_token(m_key, username, app_id, *user, now, m_config.refresh_token_ttl); // Throws
    m_logger->info("Tokens issued for app '%1'", app_id);
    return tokens;
}


void TokenService::Impl::handle_request(Connection& conn, const HTTPRequest& request)
{
    reload_users_if_changed();

    std::string_view path = request.path;
    path = path.substr(0, path.find('?'));
    HTTPMethod method = request.method;
    try {
        if (path == "/token") {
            if (method == HTTPMethod::Post)
                return handle_login(conn, request);
        }
        else if (path == "/session") {
            if (method == HTTPMethod::Post)
                return handle_refresh(conn, request);
            if (method == HTTPMethod::Delete)
                return handle_revoke(conn, request);
        }
        else if (path == "/location") {
            if (method == HTTPMethod::Get)
                return handle_location(conn);
        }
        else {
            return conn.respond(HTTPStatus::NotFound, nlohmann::json{{"error", "not_found"}});
        }
        conn.respond(HTTPStatus::MethodNotAllowed, nlohmann::json{{"error", "method_not_allowed"}});
    }
    catch (const std::exception& e) {
        // The handlers do all their work before they respond, so no response
        // has been sent yet.
        m_logger->error("Request failed: %1", e.what());
        conn.respond(HTTPStatus::InternalServerError, nlohmann::json{{"error", "server_error"}});
    }
}


void TokenService::Impl::handle_login(Connection& conn, const HTTPRequest& request)
{
    auto content_type = request.headers.find("Content-Type");
    if (content_type == request.headers.end() || content_type->second.rfind("application/json", 0) != 0 ||
        !request.body) {
        conn.respond(HTTPStatus::BadRequest, nlohmann::json{{"error", "invalid_request"}});
        return;
    }

    std::string username, password, app_id;
    try {
        auto body = nlohmann::json::parse(*request.body);
        if (!body.is_object() || !body.contains("username") || !body.contains("password") ||
            !body.contains("app_id") || !body["username"].is_string() || !body["password"].is_string() ||
            !body["app_id"].is_string())
            throw std::invalid_argument("missing fields");
        username = body["username"].get<std::string>();
        password = body["password"].get<std::string>();
        app_id = body["app_id"].get<std::string>();
    }
    catch (const std::exception&) {
        conn.respond(HTTPStatus::BadRequest, nlohmann::json{{"error", "invalid_request"}});
        return;
    }
    if (!is_valid_username(username) || password.empty() || password.size() > g_max_password_size ||
        !is_valid_app_id(app_id)) {
        conn.respond(HTTPStatus::BadRequest, nlohmann::json{{"error", "invalid_request"}});
        return;
    }

    auto result = login(username, password, app_id); // Throws
    if (auto refused = std::get_if<LoginRefused>(&result)) {
        if (*refused == LoginRefused::app_not_granted)
            respond_app_not_granted(conn);
        else
            conn.respond(HTTPStatus::Unauthorized,
                         nlohmann::json{{"error", "invalid_grant"}, {"error_code", "InvalidPassword"}});
        return;
    }
    auto& tokens = std::get<Tokens>(result);
    conn.respond(HTTPStatus::Ok, nlohmann::json{{"user_id", username},
                                                {"access_token", std::move(tokens.access_token)},
                                                {"refresh_token", std::move(tokens.refresh_token)},
                                                {"token_type", "Bearer"},
                                                {"expires_in", m_config.token_ttl.count()}});
}


void TokenService::Impl::respond_app_not_granted(Connection& conn)
{
    conn.respond(HTTPStatus::Forbidden,
                 nlohmann::json{{"error", "access_denied"}, {"error_code", "UserAppDomainMismatch"}});
}


void TokenService::Impl::handle_refresh(Connection& conn, const HTTPRequest& request)
{
    auto now = this->now();
    std::optional<RefreshTokenClaims> claims;
    if (auto token = bearer_token(request))
        claims = verify_refresh_token(m_key, *token, now);
    const UserRecord* user = claims ? m_users.find(claims->username) : nullptr;
    // A user that was removed, or whose password was changed, must log in again.
    if (!user || m_revoked.count(claims->id) || credential_fingerprint(*user) != claims->credential) {
        m_logger->info("Refresh rejected");
        conn.respond(HTTPStatus::Unauthorized,
                     nlohmann::json{{"error", "invalid_token"}, {"error_code", "InvalidSession"}});
        return;
    }
    std::optional<TokenScope> scope = m_users.scope_for(claims->username, claims->app_id);
    if (!scope) {
        m_logger->info("Refresh refused: the user is no longer granted app '%1' or any of its Realms",
                       claims->app_id);
        respond_app_not_granted(conn);
        return;
    }
    std::string access_token =
        issue_token(m_key, claims->username, claims->app_id, *scope, now, m_config.token_ttl); // Throws
    m_logger->info("Token refreshed for app '%1'", claims->app_id);
    conn.respond(HTTPStatus::Ok, nlohmann::json{{"access_token", std::move(access_token)},
                                                {"token_type", "Bearer"},
                                                {"expires_in", m_config.token_ttl.count()}});
}


void TokenService::Impl::handle_revoke(Connection& conn, const HTTPRequest& request)
{
    std::optional<RefreshTokenClaims> claims;
    if (auto token = bearer_token(request))
        claims = verify_refresh_token(m_key, *token, this->now());
    if (!claims) {
        conn.respond(HTTPStatus::Unauthorized,
                     nlohmann::json{{"error", "invalid_token"}, {"error_code", "InvalidSession"}});
        return;
    }
    revoke(*claims);
    m_logger->info("Refresh token revoked");
    conn.respond(HTTPStatus::NoContent);
}


void TokenService::Impl::handle_location(Connection& conn)
{
    if (m_config.sync_route.empty()) {
        conn.respond(HTTPStatus::NotFound, nlohmann::json{{"error", "not_found"}});
        return;
    }
    conn.respond(HTTPStatus::Ok, nlohmann::json{{"sync_route", m_config.sync_route}});
}


TokenService::TokenService(UserStore users, PKey private_key, Config config)
    : m_impl(std::make_unique<Impl>(std::move(users), std::move(private_key), std::move(config)))
{
}

TokenService::~TokenService()
{
    // Connections refer to the service, so destroy them first.
    m_impl->m_connections.clear();
    m_impl->m_next_connection.reset();
}

void TokenService::start()
{
    m_impl->start();
}

network::Endpoint TokenService::listen_endpoint() const
{
    return m_impl->m_acceptor.local_endpoint();
}

void TokenService::run()
{
    m_impl->m_service.run();
}

void TokenService::stop() noexcept
{
    m_impl->m_service.stop();
}
