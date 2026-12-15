// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#ifndef REALM_NOINST_SERVER_FLX_QUERY_HPP
#define REALM_NOINST_SERVER_FLX_QUERY_HPP

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <realm/keys.hpp>
#include <realm/obj.hpp>
#include <realm/query.hpp>

namespace realm {

class Transaction;

namespace _impl {

// Thrown when the queries of a flexible sync client are refused. The message
// is for the client.
class FlxQueryError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The subscription set of a flexible sync client, compiled against the schema
// of the server-side Realm: for each class that it has queries for, the table,
// the query, and the columns that the query reads.
//
// Whether an object matches must depend on the object alone, so that it can
// only change when the object changes. So a query may read the properties of
// the object, and of its embedded objects, but not a link to another object:
// when that object is erased, the link is gone without an instruction that
// changes the object that held it. Refused are:
//
//  - paths through a link to an object that is not embedded, as in
//    `owner.name`, `owner == NULL`, `friends.@count` and
//    `friends.@max.age`;
//  - backlinks (`@links`);
//  - SUBQUERY;
//  - SORT, DISTINCT and LIMIT, as the result would depend on other objects;
//  - objects as constants (`O12`, `L1:12`, `obj("Person", 5)`), as an object
//    key of the client means nothing on the server, and that of the server
//    changes as objects come and go;
//  - queries of embedded and asymmetric classes, and of classes without a
//    primary key.
//
// A Mixed property that holds a link is the exception that is not refused:
// it becomes null when the object that it links to is erased.
//
// The queries are parsed in the transaction that the set is compiled in.
// bind() makes them evaluate in another, without parsing or copying them
// (Query::rebind()). A set must be bound before it is used, also when the
// transaction that it was bound to has moved to another version, and it
// must not be used by more than one thread at a time.
class FlxQuerySet {
public:
    struct ClassQuery {
        std::string class_name;
        // As the client sent it
        std::string query_string;
        TableKey table;
        // The columns of the table that the query reads, sorted: the first
        // column of every path in it. An embedded object, or a collection,
        // counts as the column that holds it.
        std::vector<ColKey> columns;
        Query query;
    };

    // `body` is the JSON of a subscription set as the client sends it in the
    // IDENT and QUERY messages: an object that maps each class name to the
    // queries for that class, in a single string. Throws FlxQueryError if the
    // set is refused, for any of the reasons above, or because a class or
    // property does not exist, or because a query is not valid.
    FlxQuerySet(std::string_view body, Transaction&);

    // Makes the queries evaluate in the specified transaction. Throws
    // FlxQueryError if the table of a class is gone.
    void bind(Transaction&);

    // The query for the specified table, or null if the set has none.
    const ClassQuery* find(TableKey) const noexcept;

    // True if the query for the specified table reads the specified column.
    bool reads_column(TableKey, ColKey) const noexcept;

    // True if the object matches the query of its table, false if the set
    // has no query for its table. The object must be of the transaction that
    // the set is bound to.
    bool matches(const Obj&) const;

    // Sorted by table key
    const std::vector<ClassQuery>& get_classes() const noexcept
    {
        return m_classes;
    }

private:
    std::vector<ClassQuery> m_classes;
};

} // namespace _impl
} // namespace realm

#endif // REALM_NOINST_SERVER_FLX_QUERY_HPP
