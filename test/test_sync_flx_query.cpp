// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"

#include <random>
#include <set>
#include <string>
#include <vector>

#include <external/json/json.hpp>

#include <realm/db.hpp>
#include <realm/dictionary.hpp>
#include <realm/list.hpp>
#include <realm/set.hpp>
#include <realm/sync/noinst/server/flx_query.hpp>
#include <realm/table_view.hpp>
#include <realm/transaction.hpp>

// The queries of flexible sync clients, as the server compiles them. See
// also test_sync_flx.cpp.

using namespace realm;
using namespace realm::_impl;

namespace {

void make_schema(Group& group)
{
    TableRef address = group.add_table("class_Address", Table::Type::Embedded);
    address->add_column(type_String, "street", true);
    address->add_column(type_String, "city", true);
    TableRef person = group.add_table_with_primary_key("class_Person", type_Int, "_id");
    person->add_column(type_String, "name", true);
    person->add_column(type_Int, "age", true);
    person->add_column_list(type_Int, "scores");
    person->add_column_set(type_String, "tags");
    person->add_column_dictionary(type_Int, "attrs");
    person->add_column(type_Mixed, "mixed", true);
    person->add_column(*address, "address");
    person->add_column_list(*address, "addresses");
    person->add_column(*person, "owner");
    person->add_column_list(*person, "friends");
    TableRef dog = group.add_table_with_primary_key("class_Dog", type_Int, "_id");
    dog->add_column(type_Int, "age");
    dog->add_column(*person, "owner");
}

class Mutator {
public:
    void mutate(Transaction& tr, int num_changes)
    {
        TableRef person = tr.get_table("class_Person");
        TableRef dog = tr.get_table("class_Dog");
        for (int i = 0; i < num_changes; ++i) {
            if (person->size() < 10 || pick(10) == 0) {
                person->create_object_with_primary_key(m_next_pk++);
                continue;
            }
            Obj obj = random_object(*person);
            switch (pick(14)) {
                case 0:
                    if (person->size() > 20)
                        obj.remove();
                    break;
                case 1:
                    obj.set_any("name", pick(8) == 0 ? Mixed() : Mixed(name(pick(15))));
                    break;
                case 2:
                    obj.set_any("age", pick(8) == 0 ? Mixed() : Mixed(int64_t(pick(60))));
                    break;
                case 3: {
                    auto scores = obj.get_list<Int>("scores");
                    if (scores.size() > 0 && pick(3) == 0)
                        scores.remove(pick(int(scores.size())));
                    else
                        scores.add(int64_t(pick(100)));
                    break;
                }
                case 4: {
                    auto tags = obj.get_set<String>("tags");
                    std::string tag(1, char('a' + pick(4)));
                    if (pick(2) == 0)
                        tags.insert(tag);
                    else
                        tags.erase(tag);
                    break;
                }
                case 5: {
                    auto attrs = obj.get_dictionary("attrs");
                    std::string key(1, char('x' + pick(3)));
                    if (pick(3) == 0 && attrs.contains(key))
                        attrs.erase(key);
                    else
                        attrs.insert(key, int64_t(pick(3)));
                    break;
                }
                case 6:
                    switch (pick(4)) {
                        case 0:
                            obj.set_any("mixed", Mixed());
                            break;
                        case 1:
                            obj.set_any("mixed", Mixed(int64_t(pick(10))));
                            break;
                        case 2:
                            obj.set_any("mixed", Mixed(name(pick(10))));
                            break;
                        default:
                            obj.set_any("mixed", Mixed(pick(10) * 0.5));
                            break;
                    }
                    break;
                case 7:
                    if (pick(4) == 0) {
                        obj.set_null("address");
                    }
                    else {
                        Obj address = obj.create_and_set_linked_object(person->get_column_key("address"));
                        address.set_any("city", city());
                    }
                    break;
                case 8: {
                    auto addresses = obj.get_linklist("addresses");
                    if (addresses.size() > 0 && pick(3) == 0) {
                        addresses.remove(pick(int(addresses.size())));
                    }
                    else {
                        Obj address = addresses.create_and_insert_linked_object(addresses.size());
                        address.set_any("city", city());
                    }
                    break;
                }
                case 9:
                    obj.set("owner", random_object(*person).get_key());
                    break;
                case 10:
                    obj.get_linklist("friends").add(random_object(*person).get_key());
                    break;
                case 11:
                    if (dog->size() < 5 || pick(2) == 0)
                        dog->create_object_with_primary_key(m_next_pk++).set("age", int64_t(pick(15)));
                    else
                        random_object(*dog).set("age", int64_t(pick(15)));
                    break;
                default:
                    obj.set_any("age", Mixed(int64_t(pick(60))));
                    obj.set_any("name", Mixed(name(pick(15))));
                    break;
            }
        }
    }

private:
    std::mt19937 m_random{4711};
    int64_t m_next_pk = 0;

    int pick(int n)
    {
        return std::uniform_int_distribution<int>(0, n - 1)(m_random);
    }

    static std::string name(int i)
    {
        return "p" + std::to_string(i);
    }

    Mixed city()
    {
        static const char* cities[] = {"Oslo", "Aarhus", "Lund"};
        int i = pick(4);
        return i == 3 ? Mixed() : Mixed(cities[i]);
    }

    Obj random_object(Table& table)
    {
        return table.get_object(size_t(pick(int(table.size()))));
    }
};

// Queries that FlxQuerySet must accept, of class Person
const char* const g_person_queries[] = {
    "TRUEPREDICATE",
    "FALSEPREDICATE",
    "age > 30",
    "age == 30",
    "age == NULL",
    "age BETWEEN {20, 40}",
    "name == 'p3' OR name BEGINSWITH 'p1'",
    "NOT (age < 10) AND name != NULL",
    "name IN {'p1', 'p2', 'p5'}",
    "name CONTAINS[c] 'P1'",
    "name LIKE 'p?'",
    "name ENDSWITH '2' && age >= 10 || age == 3",
    "scores.@count > 2",
    "scores.@max >= 50",
    "scores.@sum < 100 AND scores.@size > 0",
    "ANY scores == 3",
    "ALL scores > 10",
    "NONE scores == 7",
    "scores[0] == 17",
    "'a' IN tags",
    "tags.@size == 2",
    "attrs['x'] == 1",
    "attrs.@count == 0",
    "ANY attrs.@values == 2",
    "mixed == 5",
    "mixed.@type == 'string'",
    "mixed > 2",
    "address.city == 'Oslo'",
    "address == NULL",
    "address.city == NULL AND address != NULL",
    "ANY addresses.city == 'Oslo'",
    "ALL addresses.city != 'Lund'",
    "addresses.@count > 1",
    "age + 1 > 30",
    "age * 2 < scores.@sum",
};

std::string body_of(const std::string& class_name, const std::string& query)
{
    nlohmann::json json;
    json[class_name] = query;
    return json.dump();
}

// Checks that the set, bound to the transaction, agrees with the query as
// parsed from scratch in that transaction, about every object of the class.
void check_matches(test_util::unit_test::TestContext& test_context, FlxQuerySet& set, Transaction& tr,
                   const std::string& class_name, const std::string& query)
{
    set.bind(tr);
    TableRef table = tr.get_table("class_" + class_name);
    std::set<ObjKey> expected;
    TableView view = table->query(query).find_all();
    for (std::size_t i = 0; i < view.size(); ++i)
        expected.insert(view.get_key(i));
    std::size_t mismatches = 0;
    for (Obj obj : *table) {
        if (set.matches(obj) != (expected.count(obj.get_key()) == 1))
            ++mismatches;
    }
    if (!CHECK_EQUAL(mismatches, 0))
        std::cerr << "Query: " << query << std::endl;
}

std::string refusal(Transaction& tr, const std::string& body)
{
    try {
        FlxQuerySet set(body, tr);
    }
    catch (const FlxQueryError& e) {
        return e.what();
    }
    return "accepted";
}

} // unnamed namespace


TEST(Sync_FLX_Query_AcceptedAndRefused)
{
    SHARED_GROUP_TEST_PATH(path);
    DBRef db = DB::create(path);
    {
        WriteTransaction wt{db};
        make_schema(wt.get_group());
        wt.commit();
    }
    auto rt = db->start_read();

    for (const char* query : g_person_queries)
        CHECK_EQUAL(refusal(*rt, body_of("Person", query)), "accepted");
    CHECK_EQUAL(refusal(*rt, "{}"), "accepted");
    CHECK_EQUAL(refusal(*rt, R"({"Person": "age > 3", "Dog": "age < 3"})"), "accepted");

    auto check_refused = [&](const std::string& body, const std::string& message) {
        std::string what = refusal(*rt, body);
        if (!CHECK(what.find(message) != std::string::npos))
            std::cerr << "Body: " << body << "\nError: " << what << std::endl;
    };
    auto check_query_refused = [&](const std::string& query, const std::string& message) {
        check_refused(body_of("Person", query), message);
    };

    // Not object local
    check_query_refused("owner.name == 'p1'", "'owner' is a link to an object that is not embedded");
    check_query_refused("owner == NULL", "'owner' is a link to an object that is not embedded");
    check_query_refused("friends.@count > 0", "'friends' is a link to an object that is not embedded");
    check_query_refused("ANY friends.age > 3", "'friends' is a link to an object that is not embedded");
    check_query_refused("friends.@max.age > 3", "'friends' is a link to an object that is not embedded");
    check_query_refused("age > 3 AND NOT (owner.age > 3)", "'owner' is a link to an object that is not embedded");
    check_query_refused("@links.Person.owner.@count > 0", "backlinks are not supported");
    check_query_refused("@links.@count > 0", "backlinks are not supported");
    check_query_refused("SUBQUERY(addresses, $a, $a.city == 'Oslo').@count > 0", "SUBQUERY is not supported");
    check_query_refused("age > 3 SORT(age ASC)", "SORT, DISTINCT and LIMIT are not supported");
    check_query_refused("age > 3 DISTINCT(age)", "SORT, DISTINCT and LIMIT are not supported");
    check_query_refused("TRUEPREDICATE LIMIT(5)", "SORT, DISTINCT and LIMIT are not supported");
    check_refused(body_of("Dog", "owner == obj('Person', 5)"), "is a link to an object that is not embedded");
    check_query_refused("mixed == O0", "objects as constants are not supported");
    check_query_refused("mixed == obj('Person', 5)", "objects as constants are not supported");

    // Invalid
    check_query_refused("age >", "Invalid query of class 'Person'");
    check_query_refused("height > 3", "Invalid query of class 'Person'");
    check_query_refused("age > $0", "Invalid query of class 'Person'");
    check_refused(body_of("Cat", "TRUEPREDICATE"), "Query of class 'Cat' refused: no such class");
    check_refused(body_of("Address", "TRUEPREDICATE"), "Query of class 'Address' refused: the class is embedded");
    check_refused(R"({"Person": 5})", "the query of class 'Person' is not a string");
    check_refused(R"(["age > 3"])", "not a JSON object");
    check_refused(R"({"Person": "age > 3")", "Invalid query body");
}


TEST(Sync_FLX_Query_Columns)
{
    SHARED_GROUP_TEST_PATH(path);
    DBRef db = DB::create(path);
    {
        WriteTransaction wt{db};
        make_schema(wt.get_group());
        wt.commit();
    }
    auto rt = db->start_read();
    TableRef person = rt->get_table("class_Person");
    TableRef dog = rt->get_table("class_Dog");
    auto col = [&](const char* name) {
        return person->get_column_key(name);
    };

    FlxQuerySet set(
        R"json({"Person": "age > 1 AND (address.city == 'Oslo' OR scores.@count > age) AND ANY addresses.street == NULL AND attrs['x'] == 1",
                            "Dog": "TRUEPREDICATE"})json",
        *rt);
    CHECK_EQUAL(set.get_classes().size(), 2);
    const FlxQuerySet::ClassQuery* person_query = set.find(person->get_key());
    CHECK(person_query);
    if (person_query) {
        CHECK_EQUAL(person_query->class_name, "Person");
        std::vector<ColKey> expected{col("age"), col("scores"), col("attrs"), col("address"), col("addresses")};
        std::sort(expected.begin(), expected.end());
        CHECK(person_query->columns == expected);
    }
    CHECK(set.reads_column(person->get_key(), col("age")));
    CHECK(set.reads_column(person->get_key(), col("addresses")));
    CHECK_NOT(set.reads_column(person->get_key(), col("name")));
    CHECK_NOT(set.reads_column(person->get_key(), person->get_primary_key_column()));
    const FlxQuerySet::ClassQuery* dog_query = set.find(dog->get_key());
    CHECK(dog_query && dog_query->columns.empty());
    CHECK_NOT(set.reads_column(dog->get_key(), dog->get_column_key("age")));
    CHECK_NOT(set.find(rt->find_table("class_Address")));
}


// A set is compiled once, and then bound to one transaction after the other,
// without parsing the queries again. Bound to a transaction, it must agree
// with the queries parsed in that transaction, also after the schema has
// changed, and when it goes back to an older transaction.
TEST(Sync_FLX_Query_Rebind)
{
    SHARED_GROUP_TEST_PATH(path);
    DBRef db = DB::create(path);
    Mutator mutator;
    {
        WriteTransaction wt{db};
        make_schema(wt.get_group());
        mutator.mutate(wt, 50);
        wt.commit();
    }

    struct Compiled {
        std::string class_name;
        std::string query;
        std::unique_ptr<FlxQuerySet> set;
    };
    std::vector<Compiled> compiled;
    {
        auto rt = db->start_read();
        for (const char* query : g_person_queries)
            compiled.push_back({"Person", query, std::make_unique<FlxQuerySet>(body_of("Person", query), *rt)});
        compiled.push_back({"Dog", "age > 7", std::make_unique<FlxQuerySet>(body_of("Dog", "age > 7"), *rt)});
    }

    TransactionRef previous = db->start_read();
    for (int i = 0; i < 150; ++i) {
        {
            auto wt = db->start_write();
            mutator.mutate(*wt, 20);
            TableRef person = wt->get_table("class_Person");
            if (i == 20) {
                person->add_search_index(person->get_column_key("name"));
                person->add_search_index(person->get_column_key("age"));
            }
            if (i == 40)
                person->add_column(type_Int, "height", true);
            if (i == 60)
                wt->add_table_with_primary_key("class_Cat", type_Int, "_id");
            if (i == 80) {
                person->remove_search_index(person->get_column_key("name"));
                person->remove_search_index(person->get_column_key("age"));
            }
            wt->commit();
        }
        auto current = db->start_read();
        // Most of the time, only bind to the current version, to go through
        // many transactions, so that table accessors are recycled
        bool thorough = i % 10 == 0;
        for (Compiled& c : compiled) {
            check_matches(test_context, *c.set, *current, c.class_name, c.query);
            if (thorough) {
                check_matches(test_context, *c.set, *previous, c.class_name, c.query);
                check_matches(test_context, *c.set, *current, c.class_name, c.query);
            }
        }
        if (thorough)
            previous = current;
    }

    // Bound to a write transaction, after changes in it
    auto wt = db->start_write();
    for (Compiled& c : compiled)
        c.set->bind(*wt);
    mutator.mutate(*wt, 200);
    for (Compiled& c : compiled)
        check_matches(test_context, *c.set, *wt, c.class_name, c.query);
}


TEST(Sync_FLX_Query_ClassGone)
{
    SHARED_GROUP_TEST_PATH(path);
    DBRef db = DB::create(path);
    {
        WriteTransaction wt{db};
        make_schema(wt.get_group());
        wt.commit();
    }
    auto rt = db->start_read();
    FlxQuerySet set(R"({"Dog": "age > 3"})", *rt);
    {
        WriteTransaction wt{db};
        wt.get_group().remove_table("class_Dog");
        wt.commit();
    }
    CHECK_THROW_CONTAINING_MESSAGE(set.bind(*db->start_read()), "Class 'Dog' no longer exists");
}
