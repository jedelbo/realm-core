// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#ifndef REALM_NOINST_SERVER_FLX_DOWNLOAD_HPP
#define REALM_NOINST_SERVER_FLX_DOWNLOAD_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <realm/keys.hpp>
#include <realm/object_id.hpp>
#include <realm/uuid.hpp>
#include <realm/sync/changeset.hpp>
#include <realm/sync/changeset_encoder.hpp>
#include <realm/sync/noinst/server/flx_query.hpp>

namespace realm {

class Transaction;

namespace _impl {

// Decides which instructions of a flexible sync download go to the client, and
// writes the state of the objects whose instructions cannot.
//
// A download takes the client from the server version where its last one
// ended (the beginning) to the server version that a read transaction sees
// (the end). At the beginning, the client holds exactly the objects that
// match its old queries, as they were then. That follows from the queries
// depending on the object alone (see FlxQuerySet): whether an object matches
// can only change when the object itself changes, and then the download that
// carries the change also brings the object, or takes it away. So the server
// does not need to know which objects a client holds.
//
// The filter looks at each object that the changesets of the download touch:
//  - Stable: it existed at the beginning, still exists, and no instruction
//    in the download writes a column that the old query of its class reads.
//    So it matched the old query at the beginning exactly when it does at the
//    end, which tells whether the client has it.
//  - Unstable: otherwise. The server cannot tell whether the client has it.
//
// For each object it then does one of these:
//  - Forward its instructions, if the client has it and is to keep it.
//  - Drop its instructions, if the client neither has it nor is to have it.
//  - Write its whole state (CreateObject, then every property), if the client
//    is to have it, but may not have it. That replaces what the client has.
//  - Erase it (EraseObject), if the client is not to have it, but may have
//    it. That does nothing if the client does not have it.
//
// The state is written at the end of the download, and the instructions of an
// object whose state is written are all dropped, so the client gets the object
// as it is at the end. Schema instructions always go to the client.
//
// The objects that the download does not touch are stable, so the client has
// those that match the old query. For a class whose query is the same, they
// are left alone. For one whose query changes, the filter writes those that
// match the new query, but not the old one, and erases those that match the
// old query, but not the new one.
//
// Use: scan() each changeset of the download, then decide(), then filter() each
// changeset again, in the same order, then write_objects() until it returns
// true. The query sets must be bound to the transaction while they are used
// (see FlxQuerySet::bind()). Not thread-safe.
class FlxDownloadFilter {
public:
    // `old_set` is the queries of the client at the beginning, or null if it
    // has none. `new_set` is the queries that it is to have at the end, which
    // may be the same set.
    FlxDownloadFilter(Transaction&, const FlxQuerySet* old_set, const FlxQuerySet& new_set);

    void scan(const sync::Changeset&);

    // Decides, from the state at the end, what to do with each object that
    // the scanned changesets touch, and finds the untouched objects to write
    // or erase. That runs the old and new queries of each class whose query
    // changes.
    void decide();

    // Removes the instructions that do not go to the client. Returns false if
    // none remain.
    bool filter(sync::Changeset&) const;

    // Writes the objects to write or erase, until the encoded changeset
    // reaches `max_size` bytes. Returns true when all are written.
    bool write_objects(sync::ChangesetEncoder&, std::size_t max_size);

    std::size_t num_objects_to_write() const noexcept
    {
        return m_to_write.size();
    }

    std::size_t num_objects_written() const noexcept
    {
        return m_num_written;
    }

private:
    using PrimaryKey = std::variant<std::monostate, std::int64_t, std::string, ObjectId, UUID>;

    enum class Action { drop, forward, write, erase };

    struct Object {
        bool unstable = false;
        Action action = Action::drop;
    };

    struct Class {
        std::string class_name;
        TableKey table;
        // Null if the client is not to have, or does not have, objects of the
        // class
        const FlxQuerySet::ClassQuery* old_query = nullptr;
        const FlxQuerySet::ClassQuery* new_query = nullptr;
        // The names of the columns that the old query reads
        std::set<std::string, std::less<>> old_columns;
        std::map<PrimaryKey, Object> objects;
    };

    struct ToWrite {
        const Class* cls;
        const PrimaryKey* primary_key;
        Action action;
    };

    Transaction& m_tr;
    std::map<std::string, Class, std::less<>> m_classes;
    std::vector<ToWrite> m_to_write;
    std::size_t m_num_written = 0;

    Class* find_class(const sync::Changeset&, sync::InternString table);
    const Class* find_class(const sync::Changeset&, sync::InternString table) const;
    static PrimaryKey get_primary_key(const sync::Changeset&, const sync::instr::PrimaryKey&);
};

// The name of a class whose objects the changeset changes, if there is one.
// Flexible sync clients only download, and may upload changes to the schema
// alone: their own changes to objects could leave them with objects that do
// not match their queries, or without objects that do, as the download filter
// does not take them into account.
std::optional<std::string> find_object_change(const sync::Changeset&);

} // namespace _impl
} // namespace realm

#endif // REALM_NOINST_SERVER_FLX_DOWNLOAD_HPP
