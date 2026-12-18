// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"
#include "sync_fixtures.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <realm/db.hpp>
#include <realm/dictionary.hpp>
#include <realm/list.hpp>
#include <realm/set.hpp>
#include <realm/sync/subscriptions.hpp>
#include <realm/table_view.hpp>

// Flexible sync sessions against the sync server, where the client needs to
// be configured in ways that the object store does not offer. See also
// test/object-store/sync/flx_sync.cpp.

using namespace realm;
using namespace realm::sync;
using namespace realm::fixtures;

#define TEST_CLIENT_DB(name)                                                                                         \
    SHARED_GROUP_TEST_PATH(name##_path);                                                                             \
    auto name = DB::create(make_client_replication(), name##_path);

namespace {

// Adds people [begin, end), four in each transaction. In each transaction,
// also appends the first of its new people's primary key to the scores of
// person 0, who must be there.
void add_people(DBRef db, Session& session, int begin, int end)
{
    for (int i = begin; i < end; i += 4) {
        WriteTransaction wt{db};
        TableRef table = wt.get_table("class_Person");
        for (int j = i; j < std::min(end, i + 4); ++j)
            table->create_object_with_primary_key(j).set("name", std::string(100, char('a' + j % 26)));
        table->get_object_with_primary_key(0).get_list<Int>("scores").add(i);
        session.nonsync_transact_notify(wt.commit());
    }
}

void add_person_0(DBRef db, Session& session)
{
    WriteTransaction wt{db};
    TableRef table = wt.get_group().add_table_with_primary_key("class_Person", type_Int, "_id");
    table->add_column(type_String, "name");
    table->add_column_list(type_Int, "scores");
    table->create_object_with_primary_key(0);
    session.nonsync_transact_notify(wt.commit());
}

// A new subscription set with a subscription for all people
SubscriptionSet subscribe_to_all(DBRef db, SubscriptionStore& store)
{
    auto rt = db->start_read();
    auto subs = store.get_latest().make_mutable_copy();
    subs.clear();
    subs.insert_or_assign(rt->get_table("class_Person")->where());
    return subs.commit();
}

// The type of the primary keys of the classes of the tests of filtered
// downloads
struct KeyType {
    DataType type = type_Int;
    bool nullable = false;
};

// Calls `func` with the primary key that `i` stands for. Null if nullable and
// `i` is zero.
template <class F>
decltype(auto) with_key(KeyType key_type, int i, F&& func)
{
    if (key_type.nullable && i == 0)
        return func(Mixed());
    if (key_type.type == type_String) {
        std::string key = "k" + std::to_string(i);
        return func(Mixed(StringData(key)));
    }
    if (key_type.type == type_ObjectId) {
        char hex[25];
        std::snprintf(hex, sizeof hex, "%024x", i);
        return func(Mixed(ObjectId(hex)));
    }
    if (key_type.type == type_UUID) {
        char str[37];
        std::snprintf(str, sizeof str, "00000000-0000-0000-0000-%012x", i);
        return func(Mixed(UUID(StringData(str))));
    }
    REALM_ASSERT(key_type.type == type_Int);
    return func(Mixed(int64_t(i)));
}

// The schema of the tests of filtered downloads
void add_filter_schema(DBRef db, Session& session, KeyType key_type)
{
    WriteTransaction wt{db};
    Group& group = wt.get_group();
    TableRef address = group.add_table("class_Address", Table::Type::Embedded);
    address->add_column(type_String, "street", true);
    address->add_column(type_String, "city", true);
    TableRef person = group.add_table_with_primary_key("class_Person", key_type.type, "_id", key_type.nullable);
    person->add_column(type_String, "name", true);
    person->add_column(type_Int, "age", true);
    person->add_column_list(type_Int, "scores");
    person->add_column_set(type_String, "tags");
    person->add_column_dictionary(type_Int, "attrs");
    person->add_column(type_Mixed, "mixed", true);
    person->add_column(*address, "address");
    person->add_column_list(*address, "addresses");
    person->add_column_dictionary(*address, "places");
    person->add_column(*person, "owner");
    person->add_column_list(*person, "friends");
    person->add_column_set(*person, "fans");
    TableRef dog = group.add_table_with_primary_key("class_Dog", key_type.type, "_id", key_type.nullable);
    dog->add_column(type_Int, "age");
    session.nonsync_transact_notify(wt.commit());
}

// A column for people, and cats, in the transaction where the mutator changes
// objects too
void change_filter_schema(Transaction& tr, KeyType key_type)
{
    tr.get_table("class_Person")->add_column(type_String, "nick", true);
    TableRef cat = tr.add_table_with_primary_key("class_Cat", key_type.type, "_id", key_type.nullable);
    cat->add_column(type_Int, "lives");
}

// Random changes to people and dogs, in the schema of add_filter_schema(),
// and to the nicknames of people and to cats, once change_filter_schema() has
// added them
class FilterMutator {
public:
    FilterMutator(unsigned seed, KeyType key_type)
        : m_random{seed}
        , m_key_type{key_type}
    {
    }

    void mutate(Transaction& tr, int num_changes)
    {
        TableRef person = tr.get_table("class_Person");
        TableRef dog = tr.get_table("class_Dog");
        TableRef cat = tr.get_table("class_Cat");
        ColKey nick = person->get_column_key("nick");
        for (int i = 0; i < num_changes; ++i) {
            if (person->size() < 10 || pick(12) == 0) {
                // The primary key of an erased person may come back
                with_key(m_key_type, pick(40), [&](Mixed pk) {
                    if (!person->find_primary_key(pk)) {
                        Obj obj = person->create_object_with_primary_key(pk);
                        obj.set_any("age", Mixed(int64_t(pick(60))));
                        obj.set_any("name", Mixed(name()));
                        obj.get_list<Int>("scores").add(int64_t(pick(100)));
                    }
                });
                continue;
            }
            Obj obj = random_object(*person);
            switch (pick(20)) {
                case 0:
                    if (person->size() > 15)
                        obj.remove();
                    break;
                case 1:
                    obj.set_any("name", pick(8) == 0 ? Mixed() : Mixed(name()));
                    break;
                case 2:
                case 3:
                    obj.set_any("age", pick(8) == 0 ? Mixed() : Mixed(int64_t(pick(60))));
                    break;
                case 4: {
                    auto scores = obj.get_list<Int>("scores");
                    if (scores.size() > 0 && pick(4) == 0)
                        scores.remove(pick(int(scores.size())));
                    else if (scores.size() > 1 && pick(4) == 0)
                        scores.move(0, scores.size() - 1);
                    else if (scores.size() > 0 && pick(4) == 0)
                        scores.set(pick(int(scores.size())), int64_t(pick(100)));
                    else if (pick(10) == 0)
                        scores.clear();
                    else
                        scores.insert(pick(int(scores.size()) + 1), int64_t(pick(100)));
                    break;
                }
                case 5: {
                    auto tags = obj.get_set<String>("tags");
                    std::string tag(1, char('a' + pick(4)));
                    if (pick(2) == 0)
                        tags.insert(tag);
                    else
                        tags.erase(tag);
                    break;
                }
                case 6: {
                    auto attrs = obj.get_dictionary("attrs");
                    std::string key(1, char('x' + pick(3)));
                    if (pick(3) == 0 && attrs.contains(key))
                        attrs.erase(key);
                    else
                        attrs.insert(key, int64_t(pick(3)));
                    break;
                }
                case 7:
                    mutate_mixed(obj);
                    break;
                case 8:
                    if (pick(4) == 0) {
                        obj.set_null("address");
                    }
                    else if (Obj address = obj.get_linked_object("address"); address && pick(2) == 0) {
                        address.set_any("street", Mixed(name()));
                    }
                    else {
                        ColKey col = obj.get_table()->get_column_key("address");
                        obj.create_and_set_linked_object(col).set_any("city", city());
                    }
                    break;
                case 9: {
                    auto addresses = obj.get_linklist("addresses");
                    if (addresses.size() > 0 && pick(3) == 0) {
                        addresses.remove(pick(int(addresses.size())));
                    }
                    else if (addresses.size() > 0 && pick(2) == 0) {
                        addresses.get_object(pick(int(addresses.size()))).set_any("city", city());
                    }
                    else {
                        Obj address = addresses.create_and_insert_linked_object(pick(int(addresses.size()) + 1));
                        address.set_any("city", city());
                    }
                    break;
                }
                case 10: {
                    auto places = obj.get_dictionary("places");
                    std::string key(1, char('k' + pick(3)));
                    if (pick(3) == 0 && places.contains(key))
                        places.erase(key);
                    else
                        places.create_and_insert_linked_object(key).set_any("city", city());
                    break;
                }
                case 11:
                    if (pick(3) == 0)
                        obj.set_null("owner");
                    else
                        obj.set("owner", random_object(*person).get_key());
                    break;
                case 12: {
                    auto friends = obj.get_linklist("friends");
                    if (friends.size() > 0 && pick(3) == 0)
                        friends.remove(pick(int(friends.size())));
                    else
                        friends.insert(pick(int(friends.size()) + 1), random_object(*person).get_key());
                    break;
                }
                case 13: {
                    auto fans = obj.get_linkset(obj.get_table()->get_column_key("fans"));
                    ObjKey fan = random_object(*person).get_key();
                    if (pick(3) == 0)
                        fans.erase(fan);
                    else
                        fans.insert(fan);
                    break;
                }
                case 14:
                    if (dog->size() < 5 || pick(2) == 0) {
                        with_key(m_key_type, pick(20), [&](Mixed pk) {
                            bool did_create;
                            dog->create_object_with_primary_key(pk, &did_create).set("age", int64_t(pick(15)));
                        });
                    }
                    else {
                        random_object(*dog).set("age", int64_t(pick(15)));
                    }
                    break;
                case 15:
                    if (nick)
                        obj.set_any(nick, pick(4) == 0 ? Mixed() : Mixed(nickname()));
                    break;
                case 16:
                    if (!cat)
                        break;
                    if (cat->size() < 5 || pick(2) == 0) {
                        with_key(m_key_type, pick(15), [&](Mixed pk) {
                            bool did_create;
                            cat->create_object_with_primary_key(pk, &did_create).set("lives", int64_t(pick(10)));
                        });
                    }
                    else if (pick(4) == 0) {
                        random_object(*cat).remove();
                    }
                    else {
                        random_object(*cat).set("lives", int64_t(pick(10)));
                    }
                    break;
                default:
                    obj.set_any("age", Mixed(int64_t(pick(60))));
                    obj.set_any("name", Mixed(name()));
                    break;
            }
        }
    }

private:
    std::mt19937 m_random;
    KeyType m_key_type;

    int pick(int n)
    {
        return std::uniform_int_distribution<int>(0, n - 1)(m_random);
    }

    std::string name()
    {
        return "p" + std::to_string(pick(15));
    }

    std::string nickname()
    {
        return "n" + std::to_string(pick(3));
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

    // Scalars, and lists and dictionaries nested in each other
    void mutate_mixed(Obj& obj)
    {
        ColKey col = obj.get_table()->get_column_key("mixed");
        Mixed value = obj.get_any(col);
        switch (pick(6)) {
            case 0:
                obj.set_any(col, Mixed());
                return;
            case 1:
                obj.set_any(col, Mixed(int64_t(pick(10))));
                return;
            case 2:
                obj.set_any(col, Mixed(name()));
                return;
            case 3:
                if (!value.is_type(type_List))
                    obj.set_collection(col, CollectionType::List);
                {
                    Lst<Mixed> list = obj.get_list<Mixed>(col);
                    if (pick(3) == 0) {
                        list.insert_collection(pick(int(list.size()) + 1), CollectionType::Dictionary);
                    }
                    else {
                        list.insert(pick(int(list.size()) + 1), Mixed(int64_t(pick(10))));
                    }
                }
                return;
            default:
                if (!value.is_type(type_Dictionary))
                    obj.set_collection(col, CollectionType::Dictionary);
                {
                    Dictionary dict = obj.get_dictionary(col);
                    std::string key(1, char('a' + pick(3)));
                    if (pick(3) == 0) {
                        dict.insert_collection(key, CollectionType::List);
                        auto nested = dict.get_list(key);
                        nested->add(Mixed(name()));
                    }
                    else {
                        dict.insert(key, Mixed(pick(10) * 0.5));
                    }
                }
                return;
        }
    }
};

// Writes the state of an object, with links as the primary keys of their
// targets, also of those that have been erased, and with the elements of sets
// and dictionaries in order.
class ObjectPrinter {
public:
    std::string print(const Obj& obj)
    {
        std::ostringstream out;
        print_object(out, obj);
        return out.str();
    }

private:
    void print_object(std::ostream& out, const Obj& obj)
    {
        const Table& table = *obj.get_table();
        std::vector<std::pair<std::string, ColKey>> columns;
        for (ColKey col : table.get_column_keys())
            columns.emplace_back(table.get_column_name(col), col);
        std::sort(columns.begin(), columns.end());
        out << "{";
        for (auto& [name, col] : columns) {
            out << name << ": ";
            print_property(out, obj, col);
            out << ", ";
        }
        out << "}";
    }

    void print_link(std::ostream& out, const Table& target, ObjKey key)
    {
        if (!key) {
            out << "null";
            return;
        }
        out << "->" << target.get_primary_key(key);
    }

    void print_property(std::ostream& out, const Obj& obj, ColKey col)
    {
        const Table& table = *obj.get_table();
        ConstTableRef target;
        if (col.get_type() == col_type_Link)
            target = table.get_opposite_table(col);
        if (col.is_list()) {
            out << "[";
            if (target) {
                Lst<ObjKey> list = obj.get_list<ObjKey>(col);
                for (size_t i = 0; i < list.size(); ++i) {
                    if (target->is_embedded())
                        print_object(out, target->get_object(list.get(i)));
                    else
                        print_link(out, *target, list.get(i));
                    out << ", ";
                }
            }
            else if (col.get_type() == col_type_Mixed) {
                Lst<Mixed> list = obj.get_list<Mixed>(col);
                print_mixed_list(out, list);
            }
            else {
                auto list = obj.get_listbase_ptr(col);
                for (size_t i = 0; i < list->size(); ++i)
                    out << list->get_any(i) << ", ";
            }
            out << "]";
            return;
        }
        if (col.is_set()) {
            std::vector<std::string> elements;
            if (target) {
                Set<ObjKey> set = obj.get_set<ObjKey>(col);
                for (size_t i = 0; i < set.size(); ++i) {
                    std::ostringstream elem;
                    print_link(elem, *target, set.get(i));
                    elements.push_back(elem.str());
                }
            }
            else {
                auto set = obj.get_setbase_ptr(col);
                for (size_t i = 0; i < set->size(); ++i) {
                    std::ostringstream elem;
                    elem << set->get_any(i);
                    elements.push_back(elem.str());
                }
            }
            std::sort(elements.begin(), elements.end());
            out << "(";
            for (auto& elem : elements)
                out << elem << ", ";
            out << ")";
            return;
        }
        if (col.is_dictionary()) {
            Dictionary dict = obj.get_dictionary(col);
            print_dictionary(out, dict, target);
            return;
        }
        if (target) {
            ObjKey key = obj.get_unfiltered_link(col);
            if (key && target->is_embedded())
                print_object(out, target->get_object(key));
            else
                print_link(out, *target, key);
            return;
        }
        Mixed value = obj.get_any(col);
        if (value.is_type(type_List)) {
            Lst<Mixed> list = obj.get_list<Mixed>(col);
            out << "[";
            print_mixed_list(out, list);
            out << "]";
            return;
        }
        if (value.is_type(type_Dictionary)) {
            Dictionary dict = obj.get_dictionary(col);
            print_dictionary(out, dict, nullptr);
            return;
        }
        out << value;
    }

    void print_mixed_list(std::ostream& out, Lst<Mixed>& list)
    {
        for (size_t i = 0; i < list.size(); ++i) {
            Mixed value = list.get(i);
            if (value.is_type(type_List)) {
                Lst<Mixed> nested(list, list.get_key(i));
                out << "[";
                print_mixed_list(out, nested);
                out << "]";
            }
            else if (value.is_type(type_Dictionary)) {
                Dictionary nested(list, list.get_key(i));
                print_dictionary(out, nested, nullptr);
            }
            else {
                out << value;
            }
            out << ", ";
        }
    }

    void print_dictionary(std::ostream& out, Dictionary& dict, ConstTableRef target)
    {
        std::vector<std::pair<std::string, std::string>> elements;
        for (size_t i = 0; i < dict.size(); ++i) {
            auto [key, value] = dict.get_pair(i);
            std::ostringstream elem;
            if (target && target->is_embedded()) {
                if (value.is_null())
                    elem << "null";
                else
                    print_object(elem, dict.get_object(key.get_string()));
            }
            else if (value.is_type(type_List)) {
                Lst<Mixed> nested(dict, dict.build_index(key));
                elem << "[";
                print_mixed_list(elem, nested);
                elem << "]";
            }
            else if (value.is_type(type_Dictionary)) {
                Dictionary nested(dict, dict.build_index(key));
                print_dictionary(elem, nested, nullptr);
            }
            else {
                elem << value;
            }
            elements.emplace_back(std::string(key.get_string()), elem.str());
        }
        std::sort(elements.begin(), elements.end());
        out << "{";
        for (auto& [key, value] : elements)
            out << key << ": " << value << ", ";
        out << "}";
    }
};

// The objects that match the query, by primary key. None if there is no such
// class.
std::map<std::string, std::string> matching_objects(DBRef db, const char* class_name, const char* query)
{
    ReadTransaction rt{db};
    ConstTableRef table = rt.get_table(class_name);
    std::map<std::string, std::string> objects;
    if (!table)
        return objects;
    ObjectPrinter printer;
    TableView view = table->query(query).find_all();
    for (size_t i = 0; i < view.size(); ++i) {
        Obj obj = view.get_object(i);
        std::ostringstream pk;
        pk << obj.get_primary_key();
        objects.emplace(pk.str(), printer.print(obj));
    }
    return objects;
}

} // unnamed namespace


// A bootstrap that does not fit in one DOWNLOAD message is sent in several.
// The client integrates it once, even if the connection is lost in the middle
// of it, and the server sends it again from the start.
TEST_TYPES(Sync_FLX_BootstrapOfSeveralMessages, std::false_type, std::true_type)
{
    constexpr bool reconnect = TEST_TYPE::value;

    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    ClientServerFixture::Config config;
    config.max_download_size = 1024;
    // So that the client sends the QUERY message right after IDENT, and the
    // bootstrap has the history that the client has not yet downloaded
    config.disable_upload_activation_delay = true;
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    // A partition-based session writes
    Session session_1 = fixture.make_bound_session(db_1, "/test");
    add_person_0(db_1, session_1);
    session_1.wait_for_upload_complete_or_client_stopped();

    auto store = SubscriptionStore::create(db_2);
    {
        Session session_2 = fixture.make_flx_session(db_2, store);
        session_2.wait_for_download_complete_or_client_stopped();
        auto subs = subscribe_to_all(db_2, *store);
        subs.get_state_change_notification(SubscriptionSet::State::AwaitingMark).get();
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
              SubscriptionSet::State::Complete);
    }

    // History that the flexible sync client does not have, and a new
    // subscription set
    add_people(db_1, session_1, 1, 201);
    session_1.wait_for_upload_complete_or_client_stopped();
    auto subs = subscribe_to_all(db_2, *store);

    auto more_to_come = std::make_shared<std::atomic<int>>(0);
    auto last_in_batch = std::make_shared<std::atomic<int>>(0);
    int64_t query_version = subs.version();
    Session::Config session_config;
    // The reconnect is no error
    session_config.connection_state_change_listener = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    // Only the messages of the bootstrap for the new subscription set count.
    // After the reconnect, the server may get the IDENT message, which is for
    // the old one, and start a download of the history for it, before it gets
    // the QUERY message. That download is in several messages too, the last
    // one LastInBatch, and then the bootstrap has nothing left to send.
    session_config.on_sync_client_event_hook = [=](const SyncClientHookData& data) {
        if (data.event != SyncClientHookEvent::BootstrapMessageProcessed || data.query_version != query_version)
            return SyncClientHookAction::NoAction;
        if (data.batch_state == DownloadBatchState::LastInBatch) {
            ++*last_in_batch;
            return SyncClientHookAction::NoAction;
        }
        if (++*more_to_come == 2 && reconnect)
            return SyncClientHookAction::TriggerReconnect;
        return SyncClientHookAction::NoAction;
    };
    Session session_2 = fixture.make_flx_session(db_2, store, "/test", std::move(session_config));
    subs.get_state_change_notification(SubscriptionSet::State::AwaitingMark).get();
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
          SubscriptionSet::State::Complete);

    // With a reconnect, the bootstrap is sent again from the start, unless the
    // history came first as described above
    CHECK_GREATER_EQUAL(more_to_come->load(), reconnect ? 2 : 1);
    CHECK_EQUAL(last_in_batch->load(), 1);

    ReadTransaction rt{db_2};
    ConstTableRef table = rt.get_table("class_Person");
    CHECK_EQUAL(table->size(), 201);
    // Scores would be added again if the part of the bootstrap before the
    // reconnect were integrated too
    CHECK_EQUAL(table->get_object_with_primary_key(0).get_list<Int>("scores").size(), 50);
}


// The server compiles the queries of a QUERY message once it has integrated
// the changesets that the client uploaded before it, which may create the
// classes that the queries are for.
TEST(Sync_FLX_QueryWaitsForIntegration)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);

    std::mutex mutex;
    std::condition_variable cond;
    bool hold = true;
    bool held = false;
    ClientServerFixture::Config config;
    config.server_integration_callback = [&](std::string_view) {
        std::unique_lock lock{mutex};
        held = hold;
        cond.notify_all();
        cond.wait(lock, [&] {
            return !hold;
        });
    };
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    auto store = SubscriptionStore::create(db);
    Session session = fixture.make_flx_session(db, store);
    session.wait_for_download_complete_or_client_stopped();

    // A class that only the client has
    {
        WriteTransaction wt{db};
        TableRef table = wt.get_group().add_table_with_primary_key("class_Cat", type_Int, "_id");
        table->add_column(type_Int, "lives");
        session.nonsync_transact_notify(wt.commit());
    }
    SubscriptionSet subs = [&] {
        auto rt = db->start_read();
        auto mutable_subs = store->get_latest().make_mutable_copy();
        TableRef table = rt->get_table("class_Cat");
        mutable_subs.insert_or_assign(table->where().greater(table->get_column_key("lives"), 3));
        return mutable_subs.commit();
    }();
    {
        std::unique_lock lock{mutex};
        cond.wait(lock, [&] {
            return held;
        });
    }
    // The QUERY message has had time to arrive, and the server holds it
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    subs.refresh();
    CHECK_EQUAL(subs.state(), SubscriptionSet::State::Pending);

    {
        std::lock_guard lock{mutex};
        hold = false;
    }
    cond.notify_all();
    CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
          SubscriptionSet::State::Complete);
}


// A flexible sync client may change the schema, but the server refuses its
// changes to objects, and the client has to reset. The server has none of
// the changes of the refused changeset.
TEST(Sync_FLX_ObjectWritesRefused)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    ClientServerFixture fixture(dir, test_context);
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1, "/test");
    add_person_0(db_1, session_1);
    session_1.wait_for_upload_complete_or_client_stopped();

    std::mutex mutex;
    std::condition_variable cond;
    std::optional<SessionErrorInfo> session_error;
    Session::Config session_config;
    session_config.connection_state_change_listener = [&](ConnectionState, std::optional<SessionErrorInfo> error) {
        if (!error || error->status == ErrorCodes::ConnectionClosed)
            return;
        std::lock_guard lock{mutex};
        session_error = std::move(error);
        cond.notify_all();
    };
    auto store = SubscriptionStore::create(db_2);
    Session session_2 = fixture.make_flx_session(db_2, store, "/test", std::move(session_config));
    session_2.wait_for_download_complete_or_client_stopped();
    auto subs = subscribe_to_all(db_2, *store);
    CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
          SubscriptionSet::State::Complete);

    // A new class is a change to the schema alone
    {
        WriteTransaction wt{db_2};
        TableRef table = wt.get_group().add_table_with_primary_key("class_Cat", type_Int, "_id");
        table->add_column(type_Int, "lives");
        session_2.nonsync_transact_notify(wt.commit());
    }
    session_2.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    {
        ReadTransaction rt{db_1};
        CHECK(rt.get_table("class_Cat"));
    }

    // A new column and an object, in one changeset
    {
        WriteTransaction wt{db_2};
        TableRef table = wt.get_table("class_Person");
        table->add_column(type_Int, "age");
        table->create_object_with_primary_key(1);
        session_2.nonsync_transact_notify(wt.commit());
    }
    {
        std::unique_lock lock{mutex};
        bool refused = cond.wait_for(lock, std::chrono::seconds(30), [&] {
            return session_error.has_value();
        });
        if (!CHECK(refused))
            return;
    }
    CHECK_EQUAL(session_error->status, ErrorCodes::SyncWriteNotAllowed);
    CHECK(session_error->server_requests_action == ProtocolErrorInfo::Action::ClientResetNoRecovery);
    CHECK(session_error->status.reason().find("class 'Person'") != std::string::npos);

    session_1.wait_for_download_complete_or_client_stopped();
    ReadTransaction rt{db_1};
    ConstTableRef table = rt.get_table("class_Person");
    CHECK_EQUAL(table->size(), 1);
    CHECK_NOT(table->find_primary_key(1));
    CHECK_NOT(table->get_column_key("age"));
}


extern unsigned int unit_test_random_seed;

namespace {

// The queries of the flexible sync clients of a phase of a filter test, by
// class. Empty for none.
struct FilterPhase {
    const char* person_query;
    const char* dog_query;
    const char* cat_query = "";
};

struct FilterTestOptions {
    std::vector<FilterPhase> phases = {
        {"age > 30 OR address.city == 'Oslo'", ""},
        {"age < 20", "age > 5"},
        {"age < 20", ""},
        {"TRUEPREDICATE", "TRUEPREDICATE"},
        {"", "age < 10"},
        {"name BEGINSWITH 'p1' AND scores.@count > 1", ""},
    };
    // In an order chosen by the seed, so that the bootstraps go from one set
    // of queries to others
    bool shuffle_phases = true;
    // Small, so that downloads take several DOWNLOAD messages, and some are
    // interrupted. Zero for the default.
    std::size_t max_download_size = 0;
    KeyType key_type;
    // A flexible sync client starts at the beginning of `first_phase`, and
    // has the queries of the phase `phase_offset` later, so that clients
    // have different queries. Clients with the same offset have the same
    // queries.
    struct Client {
        int first_phase = 0;
        int phase_offset = 0;
    };
    std::vector<Client> clients = {{}};
    // Phase and round in which change_filter_schema() adds a column for
    // people, and cats, if it does. Only later phases can have queries that
    // use them.
    std::optional<std::pair<int, int>> schema_change;
    // Added to the seed of the test run, which UNITTEST_RANDOM_SEED sets
    unsigned seed_offset = 0;
};

// The flexible sync clients get the objects that match their queries, and
// nothing else. A partition-based client changes people and dogs at random,
// so that they start and stop matching, are erased and come back, and link to
// people that do not match. After each round, the objects of each flexible
// sync client must be those of the server that match its queries, property by
// property. The subscriptions change between phases, so that objects that did
// not change start or stop matching, as do whole classes.
void test_download_filter(test_util::unit_test::TestContext& test_context, const FilterTestOptions& options)
{
    const unsigned seed = unit_test_random_seed + options.seed_offset;
    test_context.logger->info("Seed %1 (UNITTEST_RANDOM_SEED=%2)", seed, unit_test_random_seed);
    const bool small_downloads = (options.max_download_size != 0);
    std::vector<FilterPhase> phases = options.phases;
    if (options.shuffle_phases)
        std::shuffle(phases.begin(), phases.end(), std::mt19937{seed + 1});
    const int num_phases = int(phases.size());

    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    ClientServerFixture::Config config;
    if (small_downloads)
        config.max_download_size = options.max_download_size;
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1, "/test");
    add_filter_schema(db_1, session_1, options.key_type);
    session_1.wait_for_upload_complete_or_client_stopped();

    // An error, such as an instruction for an object that the client does
    // not have, stops the client, so that the test does not wait for ever
    auto client_error = std::make_shared<std::atomic<bool>>(false);

    struct FlxClient {
        int first_phase;
        int phase_offset;
        std::unique_ptr<DBTestPathGuard> path;
        DBRef db;
        std::shared_ptr<SubscriptionStore> store;
        std::optional<Session> session;
        // Batches, of which those of the bootstraps of the subscription sets
        // are some. With small downloads, the connection is lost now and then
        // in the middle of one, so that the client discards what it got, and
        // the server starts the download again.
        std::shared_ptr<std::atomic<int>> batches = std::make_shared<std::atomic<int>>(0);
        std::shared_ptr<std::atomic<int>> more_to_come = std::make_shared<std::atomic<int>>(0);
        std::shared_ptr<std::atomic<int>> reconnects = std::make_shared<std::atomic<int>>(0);
        int num_subscription_sets = 0;

        const FilterPhase& queries(const std::vector<FilterPhase>& phases, int phase) const
        {
            return phases[(phase + phase_offset) % phases.size()];
        }
    };
    std::vector<FlxClient> clients;
    for (std::size_t k = 0; k < options.clients.size(); ++k) {
        FlxClient client;
        client.first_phase = options.clients[k].first_phase;
        client.phase_offset = options.clients[k].phase_offset;
        client.path = std::make_unique<DBTestPathGuard>(
            test_util::get_test_path(test_context.get_test_name(), ".flx_" + std::to_string(k) + ".realm"));
        clients.push_back(std::move(client));
    }

    auto start_client = [&](FlxClient& client) {
        client.db = DB::create(make_client_replication(), *client.path);
        client.store = SubscriptionStore::create(client.db);
        Session::Config session_config;
        session_config.on_sync_client_event_hook = [batches = client.batches, more_to_come = client.more_to_come,
                                                    reconnects = client.reconnects](const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::BootstrapMessageProcessed)
                return SyncClientHookAction::NoAction;
            if (data.batch_state == DownloadBatchState::LastInBatch) {
                ++*batches;
                return SyncClientHookAction::NoAction;
            }
            int n = ++*more_to_come;
            if (n == 1 || n == 3 || n == 7) {
                ++*reconnects;
                return SyncClientHookAction::TriggerReconnect;
            }
            return SyncClientHookAction::NoAction;
        };
        session_config.connection_state_change_listener = [&, client_error](ConnectionState,
                                                                            std::optional<SessionErrorInfo> error) {
            if (!error || error->status == ErrorCodes::ConnectionClosed)
                return;
            test_context.logger->error("Client error: %1", error->status); // Throws
            *client_error = true;
            fixture.get_client().shutdown();
        };
        client.session.emplace(fixture.make_flx_session(client.db, client.store, "/test", std::move(session_config)));
        // The zeroth subscription set, which the new client gets a bootstrap of
        ++client.num_subscription_sets;
        client.session->wait_for_download_complete_or_client_stopped();
    };

    auto subscribe = [&](FlxClient& client, const FilterPhase& queries) {
        auto rt = client.db->start_read();
        auto subs = client.store->get_latest().make_mutable_copy();
        subs.clear();
        if (*queries.person_query)
            subs.insert_or_assign(rt->get_table("class_Person")->query(queries.person_query));
        if (*queries.dog_query)
            subs.insert_or_assign(rt->get_table("class_Dog")->query(queries.dog_query));
        if (*queries.cat_query)
            subs.insert_or_assign(rt->get_table("class_Cat")->query(queries.cat_query));
        ++client.num_subscription_sets;
        return subs.commit();
    };

    auto check_class = [&](FlxClient& client, std::size_t k, const char* class_name, const char* query, int phase,
                           int round) {
        std::map<std::string, std::string> expected;
        if (*query)
            expected = matching_objects(db_1, class_name, query);
        std::map<std::string, std::string> actual = matching_objects(client.db, class_name, "TRUEPREDICATE");
        auto where = [&] {
            return util::format("Seed %1, phase %2, round %3, client %4: %5", seed, phase, round, k, class_name);
        };
        if (!CHECK_EQUAL(actual.size(), expected.size()))
            test_context.logger->error("%1: %2 objects, not %3", where(), actual.size(), expected.size());
        for (auto& [pk, state] : expected) {
            auto i = actual.find(pk);
            if (!CHECK(i != actual.end())) {
                test_context.logger->error("%1 %2 is missing", where(), pk);
                continue;
            }
            if (!CHECK_EQUAL(i->second, state))
                test_context.logger->error("%1 %2 differs", where(), pk);
        }
        for (auto& [pk, state] : actual) {
            if (!CHECK(expected.count(pk) > 0))
                test_context.logger->error("%1 %2 should not be there", where(), pk);
        }
        return expected.size();
    };

    FilterMutator mutator{seed, options.key_type};
    std::size_t num_matching = 0;
    for (int phase = 0; phase < num_phases; ++phase) {
        std::vector<std::pair<FlxClient*, SubscriptionSet>> committed;
        for (FlxClient& client : clients) {
            if (phase < client.first_phase)
                continue;
            if (phase == client.first_phase)
                start_client(client);
            committed.emplace_back(&client, subscribe(client, client.queries(phases, phase)));
        }
        for (auto& [client, subs] : committed) {
            while (!client_error->load() && subs.state() != SubscriptionSet::State::Complete &&
                   subs.state() != SubscriptionSet::State::Error) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                subs.refresh();
            }
            if (!CHECK_NOT(client_error->load()))
                return;
            CHECK_EQUAL(subs.state(), SubscriptionSet::State::Complete);
        }
        for (int round = 0; round < 6; ++round) {
            // First what the bootstrap brought. The last round has a download
            // that takes several DOWNLOAD messages, if they are small.
            if (round > 0) {
                for (int i = 0; i < 5; ++i) {
                    WriteTransaction wt{db_1};
                    if (i == 0 && options.schema_change == std::make_pair(phase, round))
                        change_filter_schema(wt, options.key_type);
                    mutator.mutate(wt, round == 5 ? 30 : 6);
                    session_1.nonsync_transact_notify(wt.commit());
                }
                session_1.wait_for_upload_complete_or_client_stopped();
            }
            for (std::size_t k = 0; k < clients.size(); ++k) {
                FlxClient& client = clients[k];
                if (phase < client.first_phase)
                    continue;
                client.session->wait_for_download_complete_or_client_stopped();
                if (!CHECK_NOT(client_error->load()))
                    return;
                const FilterPhase& queries = client.queries(phases, phase);
                num_matching += check_class(client, k, "class_Person", queries.person_query, phase, round);
                num_matching += check_class(client, k, "class_Dog", queries.dog_query, phase, round);
                num_matching += check_class(client, k, "class_Cat", queries.cat_query, phase, round);
            }
        }
    }
    CHECK_GREATER(num_matching, 100);

    int batches = 0, num_subscription_sets = 0, reconnects = 0;
    for (FlxClient& client : clients) {
        batches += client.batches->load();
        num_subscription_sets += client.num_subscription_sets;
        reconnects += client.reconnects->load();
        // Each bootstrap is a batch
        CHECK_GREATER_EQUAL(client.batches->load(), client.num_subscription_sets);
    }
    if (small_downloads) {
        CHECK_GREATER(batches, num_subscription_sets);
        // How many depends on how changes come together in downloads
        CHECK_GREATER(reconnects, 0);
    }
    else {
        CHECK_EQUAL(batches, num_subscription_sets);
        CHECK_EQUAL(reconnects, 0);
    }
}

FilterTestOptions small_downloads(FilterTestOptions options)
{
    options.max_download_size = 512;
    return options;
}

} // unnamed namespace


TEST_TYPES(Sync_FLX_DownloadFilter, std::false_type, std::true_type)
{
    FilterTestOptions options;
    if (TEST_TYPE::value)
        options = small_downloads(options);
    test_download_filter(test_context, options);
}


// The filter finds objects by primary key, of each type, and null
#define KEY_TYPE(tag, key_type_, nullable_, seed_offset_)                                                            \
    struct tag {                                                                                                     \
        static void set(FilterTestOptions& options)                                                                  \
        {                                                                                                            \
            options.key_type = {key_type_, nullable_};                                                               \
            options.seed_offset = seed_offset_;                                                                      \
        }                                                                                                            \
    }
namespace {
KEY_TYPE(StringKey, type_String, false, 1);
KEY_TYPE(ObjectIdKey, type_ObjectId, false, 2);
KEY_TYPE(UUIDKey, type_UUID, false, 3);
KEY_TYPE(NullableIntKey, type_Int, true, 4);
KEY_TYPE(NullableStringKey, type_String, true, 5);
KEY_TYPE(NullableObjectIdKey, type_ObjectId, true, 6);
} // unnamed namespace
#undef KEY_TYPE

TEST_TYPES(Sync_FLX_DownloadFilter_KeyTypes, StringKey, ObjectIdKey, UUIDKey, NullableIntKey, NullableStringKey,
           NullableObjectIdKey)
{
    FilterTestOptions options = small_downloads({});
    TEST_TYPE::set(options);
    test_download_filter(test_context, options);
}


// Clients with the same queries, which share what the server compiles of
// them, clients with other queries, and a client that starts late, with a
// bootstrap of a long history
TEST_TYPES(Sync_FLX_DownloadFilter_SeveralClients, std::false_type, std::true_type)
{
    FilterTestOptions options;
    if (TEST_TYPE::value)
        options = small_downloads(options);
    options.clients = {{0, 0}, {0, 0}, {0, 2}, {3, 1}};
    test_download_filter(test_context, options);
}


// The writer adds a column for people and a class while the clients download,
// in a transaction that changes objects too. Then the clients subscribe to
// queries that use them, one of them from the start.
TEST_TYPES(Sync_FLX_DownloadFilter_SchemaChanges, std::false_type, std::true_type)
{
    FilterTestOptions options;
    if (TEST_TYPE::value)
        options = small_downloads(options);
    options.phases = {
        {"age > 30", "age > 5"},
        {"age < 20", ""},
        {"nick == 'n1' OR age < 10", "", "lives > 3"},
        {"TRUEPREDICATE", "", "TRUEPREDICATE"},
        {"nick != 'n1'", "age < 10", "lives < 5"},
    };
    options.shuffle_phases = false;
    options.schema_change = std::make_pair(1, 3);
    options.clients = {{0, 0}, {3, 0}};
    test_download_filter(test_context, options);
}
