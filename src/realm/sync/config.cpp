////////////////////////////////////////////////////////////////////////////
//
// Copyright 2015 Realm Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
////////////////////////////////////////////////////////////////////////////

#include <realm/sync/config.hpp>
#include <realm/sync/client.hpp>
#include <realm/sync/protocol.hpp>
#include <realm/sync/network/network.hpp>

#include <ostream>

namespace realm {
namespace {

constexpr static std::string_view s_middle_part(" Logs: ");
std::string format_sync_error_message(const Status& status, std::optional<std::string_view> log_url)
{
    if (!log_url) {
        return status.reason();
    }

    return util::format("%1%2%3", status.reason(), s_middle_part, *log_url);
}

} // namespace
// sync defines its own copy of port_type to avoid depending on network.hpp, but they should be the same.
static_assert(std::is_same_v<sync::port_type, sync::network::Endpoint::port_type>);

using ProtocolError = realm::sync::ProtocolError;

SyncError::SyncError(Status orig_status, bool is_fatal, std::optional<std::string_view> server_log,
                     std::vector<sync::CompensatingWriteErrorInfo> compensating_writes)
    : status(orig_status.code(), format_sync_error_message(orig_status, server_log))
    , is_fatal(is_fatal)
    , simple_message(std::string_view(status.reason()).substr(0, orig_status.reason().size()))
    , compensating_writes_info(std::move(compensating_writes))
{
    if (server_log) {
        logURL = std::string_view(status.reason()).substr(simple_message.size() + s_middle_part.size());
    }
}

/// The error indicates a client reset situation.
bool SyncError::is_client_reset_requested() const
{
    if (server_requests_action == sync::ProtocolErrorInfo::Action::ClientReset ||
        server_requests_action == sync::ProtocolErrorInfo::Action::ClientResetNoRecovery) {
        return true;
    }
    if (status == ErrorCodes::AutoClientResetFailed) {
        return true;
    }
    return false;
}

SyncConfig::SyncConfig(std::shared_ptr<SyncUser> user)
    : user(std::move(user))
{
}

SyncConfig::SyncConfig(std::shared_ptr<SyncUser> user, std::string partition)
    : user(std::move(user))
    , partition(std::move(partition))
{
}

SyncConfig::SyncConfig(std::shared_ptr<SyncUser> user, FLXSyncEnabled)
    : user(std::move(user))
    , flx_sync_requested(true)
{
}

// The sync server's rules for a segment of a Realm's path (see _impl::parse_virtual_path()), without the
// quotes it tolerates for old partition values.
static bool is_valid_partition_segment(std::string_view segment) noexcept
{
    if (segment.empty() || segment.front() == '.')
        return false;
    // The server stores the Realm at "<segment>.realm" next to a directory "<segment>" for the partitions below it
    for (std::string_view suffix : {".realm", ".realm.lock", ".realm.management"}) {
        if (segment.size() >= suffix.size() && segment.substr(segment.size() - suffix.size()) == suffix)
            return false;
    }
    for (char c : segment) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                  c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool SyncConfig::is_valid_partition(std::string_view partition) noexcept
{
    if (partition.empty() || partition.size() > 128)
        return false;
    while (true) {
        auto slash = partition.find('/');
        if (!is_valid_partition_segment(partition.substr(0, slash)))
            return false;
        if (slash == std::string_view::npos)
            return true;
        partition.remove_prefix(slash + 1);
    }
}

void SyncConfig::validate_partition(std::string_view partition)
{
    if (!is_valid_partition(partition))
        throw InvalidArgument(ErrorCodes::BadSyncPartitionValue,
                              util::format("Invalid partition '%1': use one or more segments separated by '/', each "
                                           "of characters from A-Z a-z 0-9 . _ -, not starting with '.' and not "
                                           "ending with '.realm'; at most 128 characters in all",
                                           partition));
}

} // namespace realm
