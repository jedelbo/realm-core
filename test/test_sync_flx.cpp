// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"
#include "sync_fixtures.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

// The schema of the tests of filtered downloads
void add_filter_schema(DBRef db, Session& session)
{
    WriteTransaction wt{db};
    Group& group = wt.get_group();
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
    person->add_column_dictionary(*address, "places");
    person->add_column(*person, "owner");
    person->add_column_list(*person, "friends");
    person->add_column_set(*person, "fans");
    TableRef dog = group.add_table_with_primary_key("class_Dog", type_Int, "_id");
    dog->add_column(type_Int, "age");
    session.nonsync_transact_notify(wt.commit());
}

// Random changes to people and dogs, in the schema of add_filter_schema()
class FilterMutator {
public:
    explicit FilterMutator(unsigned seed)
        : m_random{seed}
    {
    }

    void mutate(Transaction& tr, int num_changes)
    {
        TableRef person = tr.get_table("class_Person");
        TableRef dog = tr.get_table("class_Dog");
        for (int i = 0; i < num_changes; ++i) {
            if (person->size() < 10 || pick(12) == 0) {
                // The primary key of an erased person may come back
                int64_t pk = pick(40);
                if (!person->find_primary_key(pk)) {
                    Obj obj = person->create_object_with_primary_key(pk);
                    obj.set_any("age", Mixed(int64_t(pick(60))));
                    obj.set_any("name", Mixed(name()));
                    obj.get_list<Int>("scores").add(int64_t(pick(100)));
                }
                continue;
            }
            Obj obj = random_object(*person);
            switch (pick(18)) {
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
                        bool did_create;
                        dog->create_object_with_primary_key(int64_t(pick(20)), &did_create)
                            .set("age", int64_t(pick(15)));
                    }
                    else {
                        random_object(*dog).set("age", int64_t(pick(15)));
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

    int pick(int n)
    {
        return std::uniform_int_distribution<int>(0, n - 1)(m_random);
    }

    std::string name()
    {
        return "p" + std::to_string(pick(15));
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

// The objects that match the query, by primary key
std::map<int64_t, std::string> matching_objects(DBRef db, const char* class_name, const char* query)
{
    ReadTransaction rt{db};
    ConstTableRef table = rt.get_table(class_name);
    std::map<int64_t, std::string> objects;
    ObjectPrinter printer;
    TableView view = table->query(query).find_all();
    for (size_t i = 0; i < view.size(); ++i) {
        Obj obj = view.get_object(i);
        objects.emplace(obj.get_primary_key().get_int(), printer.print(obj));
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
    Session::Config session_config;
    // The reconnect is no error
    session_config.connection_state_change_listener = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    session_config.on_sync_client_event_hook = [=](const SyncClientHookData& data) {
        if (data.event != SyncClientHookEvent::BootstrapMessageProcessed)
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

    CHECK_GREATER(more_to_come->load(), reconnect ? 2 : 0);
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


// The client gets the objects that match its queries, and nothing else. A
// partition-based client changes people and dogs at random, so that they
// start and stop matching, are erased and come back, and link to people that
// do not match. After each round, the objects of the flexible sync client must
// be those of the server that match its queries, property by property. The
// subscriptions change between phases, so that objects that did not change
// start or stop matching, as do whole classes. With a small download size,
// downloads take several DOWNLOAD messages, and some are interrupted.
TEST_TYPES(Sync_FLX_DownloadFilter, std::false_type, std::true_type)
{
    constexpr bool small_downloads = TEST_TYPE::value;
    // The queries of each phase, of people and of dogs. Empty for none.
    const std::pair<const char*, const char*> phases[] = {
        {"age > 30 OR address.city == 'Oslo'", ""},
        {"age < 20", "age > 5"},
        {"age < 20", ""},
        {"TRUEPREDICATE", "TRUEPREDICATE"},
        {"", "age < 10"},
        {"name BEGINSWITH 'p1' AND scores.@count > 1", ""},
    };

    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    ClientServerFixture::Config config;
    if (small_downloads)
        config.max_download_size = 512;
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1, "/test");
    add_filter_schema(db_1, session_1);
    session_1.wait_for_upload_complete_or_client_stopped();

    // Batches, of which those of the bootstraps of the subscription sets
    // are some. With small downloads, the connection is lost now and then in
    // the middle of one, so that the client discards what it got, and the
    // server starts the download again.
    auto batches = std::make_shared<std::atomic<int>>(0);
    auto more_to_come = std::make_shared<std::atomic<int>>(0);
    auto reconnects = std::make_shared<std::atomic<int>>(0);
    Session::Config session_config;
    session_config.on_sync_client_event_hook = [=](const SyncClientHookData& data) {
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
    // An error, such as an instruction for an object that the client does
    // not have, stops the client, so that the test does not wait for ever
    auto client_error = std::make_shared<std::atomic<bool>>(false);
    session_config.connection_state_change_listener = [&, client_error](ConnectionState,
                                                                        std::optional<SessionErrorInfo> error) {
        if (!error || error->status == ErrorCodes::ConnectionClosed)
            return;
        test_context.logger->error("Client error: %1", error->status); // Throws
        *client_error = true;
        fixture.get_client().shutdown();
    };
    auto store = SubscriptionStore::create(db_2);
    Session session_2 = fixture.make_flx_session(db_2, store, "/test", std::move(session_config));
    session_2.wait_for_download_complete_or_client_stopped();

    auto check_class = [&](const char* class_name, const char* query, int phase, int round) {
        std::map<int64_t, std::string> expected;
        if (*query)
            expected = matching_objects(db_1, class_name, query);
        std::map<int64_t, std::string> actual = matching_objects(db_2, class_name, "TRUEPREDICATE");
        CHECK_EQUAL(actual.size(), expected.size());
        for (auto& [pk, state] : expected) {
            auto i = actual.find(pk);
            if (!CHECK(i != actual.end())) {
                test_context.logger->error("Phase %1, round %2: %3 %4 is missing", phase, round, class_name, pk);
                continue;
            }
            if (!CHECK_EQUAL(i->second, state))
                test_context.logger->error("Phase %1, round %2: %3 %4 differs", phase, round, class_name, pk);
        }
        for (auto& [pk, state] : actual) {
            if (!CHECK(expected.count(pk) > 0))
                test_context.logger->error("Phase %1, round %2: %3 %4 should not be there", phase, round, class_name,
                                           pk);
        }
        return expected.size();
    };

    FilterMutator mutator{4711};
    int num_phases = int(std::size(phases));
    std::size_t num_matching = 0;
    for (int phase = 0; phase < num_phases; ++phase) {
        auto [person_query, dog_query] = phases[phase];
        {
            auto rt = db_2->start_read();
            auto subs = store->get_latest().make_mutable_copy();
            subs.clear();
            if (*person_query)
                subs.insert_or_assign(rt->get_table("class_Person")->query(person_query));
            if (*dog_query)
                subs.insert_or_assign(rt->get_table("class_Dog")->query(dog_query));
            auto committed = subs.commit();
            while (!client_error->load() && committed.state() != SubscriptionSet::State::Complete &&
                   committed.state() != SubscriptionSet::State::Error) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                committed.refresh();
            }
            if (!CHECK_NOT(client_error->load()))
                return;
            CHECK_EQUAL(committed.state(), SubscriptionSet::State::Complete);
        }
        for (int round = 0; round < 6; ++round) {
            // First what the bootstrap brought
            if (round > 0) {
                for (int i = 0; i < 5; ++i) {
                    WriteTransaction wt{db_1};
                    mutator.mutate(wt, 6);
                    session_1.nonsync_transact_notify(wt.commit());
                }
                session_1.wait_for_upload_complete_or_client_stopped();
                session_2.wait_for_download_complete_or_client_stopped();
                if (!CHECK_NOT(client_error->load()))
                    return;
            }
            num_matching += check_class("class_Person", person_query, phase, round);
            num_matching += check_class("class_Dog", dog_query, phase, round);
        }
    }
    CHECK_GREATER(num_matching, 100);
    if (small_downloads) {
        CHECK_GREATER(batches->load(), num_phases);
        // How many depends on how changes come together in downloads
        CHECK_GREATER(reconnects->load(), 0);
    }
    else {
        CHECK_EQUAL(batches->load(), num_phases);
        CHECK_EQUAL(reconnects->load(), 0);
    }
}
