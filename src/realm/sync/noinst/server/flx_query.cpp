// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <realm/sync/noinst/server/flx_query.hpp>

#include <algorithm>
#include <new>

#include <external/json/json.hpp>

#include <realm/group.hpp>
#include <realm/parser/driver.hpp>
#include <realm/parser/keypath_mapping.hpp>
#include <realm/parser/query_parser.hpp>
#include <realm/transaction.hpp>
#include <realm/util/to_string.hpp>

using namespace realm;
using namespace realm::_impl;
using namespace realm::query_parser;

namespace {

// Walks the parse tree of a query, after it has been turned into a Query, to
// refuse what does not depend on the object alone, and to record the columns
// that the query reads.
class Checker {
public:
    Checker(ParserDriver& driver, std::vector<ColKey>& columns)
        : m_driver(driver)
        , m_columns(columns)
    {
    }

    void check(QueryNode* node)
    {
        if (dynamic_cast<TrueOrFalseNode*>(node)) {
            return;
        }
        if (auto logical = dynamic_cast<LogicalNode*>(node)) {
            for (QueryNode* child : logical->children)
                check(child);
            return;
        }
        if (auto not_node = dynamic_cast<NotNode*>(node)) {
            check(not_node->query);
            return;
        }
        if (auto equality = dynamic_cast<EqualityNode*>(node)) {
            check_values(equality->values);
            return;
        }
        if (auto relational = dynamic_cast<RelationalNode*>(node)) {
            check_values(relational->values);
            return;
        }
        if (auto string_ops = dynamic_cast<StringOpsNode*>(node)) {
            check_values(string_ops->values);
            return;
        }
        if (auto between = dynamic_cast<BetweenNode*>(node)) {
            check(between->prop);
            check(between->limits);
            return;
        }
#if REALM_ENABLE_GEOSPATIAL
        if (auto geo_within = dynamic_cast<GeoWithinNode*>(node)) {
            check(geo_within->prop);
            return;
        }
#endif
        throw FlxQueryError("unsupported kind of condition");
    }

private:
    ParserDriver& m_driver;
    std::vector<ColKey>& m_columns;

    void check_values(const std::vector<ExpressionNode*>& values)
    {
        for (ExpressionNode* value : values)
            check(value);
    }

    void check(ExpressionNode* node)
    {
        if (auto constant = dynamic_cast<ConstantNode*>(node)) {
            // The key of an object means nothing outside the Realm that it is
            // of, and the server resolves a primary key only once.
            if (constant->type == ConstantNode::LINK || constant->type == ConstantNode::TYPED_LINK ||
                constant->has_target_table())
                throw FlxQueryError("objects as constants are not supported");
            return;
        }
        if (auto list = dynamic_cast<ListNode*>(node)) {
            for (ConstantNode* element : list->elements)
                check(element);
            return;
        }
        if (dynamic_cast<GeospatialNode*>(node)) {
            return;
        }
        if (auto property = dynamic_cast<PropertyNode*>(node)) {
            check(*property);
            return;
        }
        if (auto aggregate = dynamic_cast<AggrNode*>(node)) {
            check(*aggregate->get_property());
            return;
        }
        if (dynamic_cast<SubqueryNode*>(node)) {
            throw FlxQueryError("SUBQUERY is not supported");
        }
        if (auto operation = dynamic_cast<OperationNode*>(node)) {
            check(operation->m_left);
            check(operation->m_right);
            return;
        }
        throw FlxQueryError("unsupported kind of expression");
    }

    // A path may go into embedded objects, as the only way to change one is
    // through the object that holds it. Not through a link to another object,
    // and not even to compare the link, or to count the links in a list: if
    // the other object is erased, the link is gone, and the object that held
    // it has changed without being changed.
    void check(const PropertyNode& property)
    {
        if (property.get_identifier().compare(0, 6, "@links") == 0)
            throw FlxQueryError("backlinks are not supported");
        const auto& hops = property.link_chain().get_link_cols();
        ConstTableRef table = m_driver.m_base_table;
        for (const ExtendedColumnKey& hop : hops) {
            ColKey col_key = hop;
            if (col_key.get_type() == col_type_BackLink)
                throw FlxQueryError("backlinks are not supported");
            table = table->get_opposite_table(col_key);
            if (!table->is_embedded()) {
                throw FlxQueryError(util::format("'%1' is a link to an object that is not embedded",
                                                 m_driver.m_base_table->get_column_name(hops.front())));
            }
        }
        ColKey first;
        if (!hops.empty()) {
            first = hops.front();
        }
        else {
            first = m_driver.m_base_table->get_column_key(property.get_identifier());
        }
        if (!first)
            throw FlxQueryError(util::format("unexpected property '%1'", property.get_identifier()));
        m_columns.push_back(first);
    }
};

FlxQuerySet::ClassQuery compile(Transaction& tr, std::string_view class_name, const std::string& query_string)
{
    Group::TableNameBuffer buffer;
    StringData table_name = Group::class_name_to_table_name(class_name, buffer);
    TableRef table = tr.get_table(table_name);
    if (!table)
        throw FlxQueryError("no such class");
    if (table->is_embedded())
        throw FlxQueryError("the class is embedded");
    if (table->is_asymmetric())
        throw FlxQueryError("the class is asymmetric");
    // A download identifies objects by primary key
    if (!table->get_primary_key_column())
        throw FlxQueryError("the class has no primary key");

    NoArguments args;
    KeyPathMapping mapping;
    ParserDriver driver(table, args, mapping);
    driver.parse(query_string);
    if (driver.ordering && !driver.ordering->orderings.empty())
        throw FlxQueryError("SORT, DISTINCT and LIMIT are not supported");
    driver.result->canonicalize();
    Query query = driver.result->visit(&driver);

    FlxQuerySet::ClassQuery result{std::string(class_name), query_string, table->get_key(), {}, std::move(query)};
    Checker(driver, result.columns).check(driver.result);
    std::sort(result.columns.begin(), result.columns.end());
    result.columns.erase(std::unique(result.columns.begin(), result.columns.end()), result.columns.end());
    return result;
}

} // anonymous namespace


FlxQuerySet::FlxQuerySet(std::string_view body, Transaction& tr)
{
    nlohmann::json json;
    try {
        json = nlohmann::json::parse(body);
    }
    catch (const nlohmann::json::exception& e) {
        throw FlxQueryError(util::format("Invalid query body: %1", e.what()));
    }
    if (!json.is_object())
        throw FlxQueryError("Invalid query body: not a JSON object");

    for (const auto& [class_name, query_string] : json.items()) {
        if (!query_string.is_string())
            throw FlxQueryError(
                util::format("Invalid query body: the query of class '%1' is not a string", class_name));
        try {
            m_classes.push_back(compile(tr, class_name, query_string.get<std::string>()));
        }
        catch (const FlxQueryError& e) {
            throw FlxQueryError(util::format("Query of class '%1' refused: %2", class_name, e.what()));
        }
        catch (const std::bad_alloc&) {
            throw;
        }
        catch (const std::exception& e) {
            throw FlxQueryError(util::format("Invalid query of class '%1': %2", class_name, e.what()));
        }
    }
    std::sort(m_classes.begin(), m_classes.end(), [](const ClassQuery& a, const ClassQuery& b) {
        return a.table < b.table;
    });
}


void FlxQuerySet::bind(Transaction& tr)
{
    for (ClassQuery& class_query : m_classes) {
        Group::TableNameBuffer buffer;
        StringData table_name = Group::class_name_to_table_name(class_query.class_name, buffer);
        if (tr.find_table(table_name) != class_query.table)
            throw FlxQueryError(util::format("Class '%1' no longer exists", class_query.class_name));
        class_query.query.rebind(tr.get_table(class_query.table));
    }
}


auto FlxQuerySet::find(TableKey table) const noexcept -> const ClassQuery*
{
    auto i = std::lower_bound(m_classes.begin(), m_classes.end(), table, [](const ClassQuery& a, TableKey key) {
        return a.table < key;
    });
    if (i == m_classes.end() || i->table != table)
        return nullptr;
    return &*i;
}


bool FlxQuerySet::reads_column(TableKey table, ColKey column) const noexcept
{
    const ClassQuery* class_query = find(table);
    return class_query && std::binary_search(class_query->columns.begin(), class_query->columns.end(), column);
}


bool FlxQuerySet::matches(const Obj& obj) const
{
    const ClassQuery* class_query = find(obj.get_table()->get_key());
    return class_query && class_query->query.eval_object(obj);
}
