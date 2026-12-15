// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <realm/sync/noinst/server/flx_download.hpp>

#include <string_view>
#include <type_traits>

#include <realm/dictionary.hpp>
#include <realm/group.hpp>
#include <realm/list.hpp>
#include <realm/set.hpp>
#include <realm/table.hpp>
#include <realm/table_view.hpp>
#include <realm/transaction.hpp>

using namespace realm;
using namespace realm::_impl;

using sync::InternString;

namespace {

// Writes the state of objects of the transaction as instructions.
class ObjectWriter {
public:
    ObjectWriter(sync::ChangesetEncoder& encoder, Transaction& tr)
        : m_encoder(encoder)
        , m_tr(tr)
    {
    }

    void write(const Obj& obj)
    {
        Location loc = top_location(*obj.get_table(), obj.get_primary_key());
        sync::Instruction::CreateObject create;
        create.table = loc.table;
        create.object = loc.object;
        m_encoder(create); // Throws
        write_properties(obj, loc);
    }

    void erase(const Table& table, Mixed primary_key)
    {
        Location loc = top_location(table, primary_key);
        sync::Instruction::EraseObject erase;
        erase.table = loc.table;
        erase.object = loc.object;
        m_encoder(erase); // Throws
    }

private:
    // Where a property or an element of a collection is, as a path from a top
    // level object
    struct Location {
        InternString table;
        sync::Instruction::PrimaryKey object;
        bool has_field = false;
        InternString field;
        sync::Instruction::Path path;

        Location child(InternString name) const
        {
            Location loc = *this;
            if (has_field) {
                loc.path.push_back(name);
            }
            else {
                loc.has_field = true;
                loc.field = name;
            }
            return loc;
        }

        Location child(std::size_t index) const
        {
            REALM_ASSERT(has_field);
            Location loc = *this;
            loc.path.push_back(std::uint32_t(index));
            return loc;
        }

        void apply_to(sync::Instruction::PathInstruction& instr) const
        {
            REALM_ASSERT(has_field);
            instr.table = table;
            instr.object = object;
            instr.field = field;
            instr.path = path;
        }
    };

    sync::ChangesetEncoder& m_encoder;
    Transaction& m_tr;

    Location top_location(const Table& table, Mixed primary_key)
    {
        Location loc;
        loc.table = m_encoder.intern_string(table.get_class_name()); // Throws
        loc.object = as_primary_key(primary_key);                    // Throws
        return loc;
    }

    sync::Instruction::PrimaryKey as_primary_key(Mixed value)
    {
        if (value.is_null())
            return mpark::monostate{};
        switch (value.get_type()) {
            case type_Int:
                return value.get<std::int64_t>();
            case type_String:
                return m_encoder.intern_string(value.get<StringData>()); // Throws
            case type_ObjectId:
                return value.get<ObjectId>();
            case type_UUID:
                return value.get<UUID>();
            default:
                break;
        }
        REALM_UNREACHABLE();
    }

    sync::Instruction::Payload link_payload(const Table& target, ObjKey key)
    {
        // A link to an object that was erased is kept, as on the clients, so
        // that it comes back if the object is created again.
        sync::Instruction::Payload::Link link;
        link.target_table = m_encoder.intern_string(target.get_class_name()); // Throws
        link.target = as_primary_key(target.get_primary_key(key));            // Throws
        return sync::Instruction::Payload{link};
    }

    // An embedded object comes out as ObjectValue, and its properties must be
    // written after it. The data of strings and binaries is not copied: the
    // payload must be encoded before the next one is made.
    sync::Instruction::Payload as_payload(const Table& table, ColKey col, Mixed value)
    {
        if (value.is_null())
            return sync::Instruction::Payload{};
        switch (value.get_type()) {
            case type_Int:
                return sync::Instruction::Payload{value.get<std::int64_t>()};
            case type_Bool:
                return sync::Instruction::Payload{value.get<bool>()};
            case type_Float:
                return sync::Instruction::Payload{value.get<float>()};
            case type_Double:
                return sync::Instruction::Payload{value.get<double>()};
            case type_String: {
                sync::StringBufferRange range = m_encoder.add_string_range(value.get<StringData>());
                return sync::Instruction::Payload{range};
            }
            case type_Binary: {
                BinaryData binary = value.get<BinaryData>();
                sync::StringBufferRange range = m_encoder.add_string_range(StringData{binary.data(), binary.size()});
                const bool is_binary = true;
                return sync::Instruction::Payload{range, is_binary};
            }
            case type_Timestamp:
                return sync::Instruction::Payload{value.get<Timestamp>()};
            case type_Decimal:
                return sync::Instruction::Payload{value.get<Decimal128>()};
            case type_ObjectId:
                return sync::Instruction::Payload{value.get<ObjectId>()};
            case type_UUID:
                return sync::Instruction::Payload{value.get<UUID>()};
            case type_Link: {
                ConstTableRef target = table.get_opposite_table(col);
                if (target->is_embedded())
                    return sync::Instruction::Payload::ObjectValue{};
                return link_payload(*target, value.get<ObjKey>()); // Throws
            }
            case type_TypedLink: {
                ObjLink link = value.get<ObjLink>();
                ConstTableRef target = m_tr.get_table(link.get_table_key());
                if (target->is_embedded())
                    return sync::Instruction::Payload::ObjectValue{};
                return link_payload(*target, link.get_obj_key()); // Throws
            }
            default:
                break;
        }
        // Not in the enumeration
        if (value.is_type(type_List))
            return sync::Instruction::Payload{sync::Instruction::Payload::List{}};
        if (value.is_type(type_Dictionary))
            return sync::Instruction::Payload{sync::Instruction::Payload::Dictionary{}};
        REALM_UNREACHABLE();
    }

    void write_clear(const Location& loc, sync::Instruction::CollectionType type)
    {
        sync::Instruction::Clear clear;
        loc.apply_to(clear);
        clear.collection_type = type;
        m_encoder(clear); // Throws
    }

    void write_update(const Location& loc, sync::Instruction::Payload value)
    {
        sync::Instruction::Update update;
        loc.apply_to(update);
        update.value = value;
        update.is_default = false;
        m_encoder(update); // Throws
    }

    void write_array_insert(const Location& loc, std::size_t index, sync::Instruction::Payload value)
    {
        sync::Instruction::ArrayInsert insert;
        loc.child(index).apply_to(insert);
        insert.value = value;
        insert.prior_size = std::uint32_t(index);
        m_encoder(insert); // Throws
    }

    void write_properties(const Obj& obj, const Location& loc)
    {
        const Table& table = *obj.get_table();
        ColKey pk_col = table.get_primary_key_column();
        for (ColKey col : table.get_column_keys()) {
            if (col == pk_col)
                continue;
            Location prop = loc.child(m_encoder.intern_string(table.get_column_name(col))); // Throws
            write_property(obj, col, prop);                                                 // Throws
        }
    }

    // Writes the elements of a list, a set or a dictionary after its Clear.
    void write_property(const Obj& obj, ColKey col, const Location& loc)
    {
        const Table& table = *obj.get_table();
        if (col.is_list()) {
            write_clear(loc, sync::Instruction::CollectionType::List); // Throws
            if (col.get_type() == col_type_Link) {
                // With the links to erased objects, so that the indexes of
                // later instructions are the same as on the server
                ConstTableRef target = table.get_opposite_table(col);
                Lst<ObjKey> list = obj.get_list<ObjKey>(col);
                for (std::size_t i = 0; i < list.size(); ++i) {
                    ObjKey key = list.get(i);
                    if (target->is_embedded()) {
                        write_array_insert(loc, i, sync::Instruction::Payload::ObjectValue{}); // Throws
                        write_properties(target->get_object(key), loc.child(i));               // Throws
                    }
                    else {
                        write_array_insert(loc, i, link_payload(*target, key)); // Throws
                    }
                }
            }
            else if (col.get_type() == col_type_Mixed) {
                Lst<Mixed> list = obj.get_list<Mixed>(col);
                write_mixed_list(list, loc); // Throws
            }
            else {
                auto list = obj.get_listbase_ptr(col);
                for (std::size_t i = 0; i < list->size(); ++i)
                    write_array_insert(loc, i, as_payload(table, col, list->get_any(i))); // Throws
            }
            return;
        }
        if (col.is_set()) {
            write_clear(loc, sync::Instruction::CollectionType::Set); // Throws
            auto write_insert = [&](Mixed value) {
                sync::Instruction::SetInsert insert;
                loc.apply_to(insert);
                insert.value = as_payload(table, col, value);
                m_encoder(insert); // Throws
            };
            if (col.get_type() == col_type_Link) {
                Set<ObjKey> set = obj.get_set<ObjKey>(col);
                for (std::size_t i = 0; i < set.size(); ++i)
                    write_insert(set.get(i)); // Throws
            }
            else {
                auto set = obj.get_setbase_ptr(col);
                for (std::size_t i = 0; i < set->size(); ++i)
                    write_insert(set->get_any(i)); // Throws
            }
            return;
        }
        if (col.is_dictionary()) {
            write_clear(loc, sync::Instruction::CollectionType::Dictionary); // Throws
            Dictionary dict = obj.get_dictionary(col);
            write_dictionary(dict, table, col, loc); // Throws
            return;
        }
        if (col.get_type() == col_type_Link) {
            // With a link to an erased object, as for lists
            ObjKey key = obj.get_unfiltered_link(col);
            if (!key) {
                write_update(loc, sync::Instruction::Payload{}); // Throws
                return;
            }
            ConstTableRef target = table.get_opposite_table(col);
            if (target->is_embedded()) {
                write_update(loc, sync::Instruction::Payload::ObjectValue{}); // Throws
                write_properties(target->get_object(key), loc);               // Throws
                return;
            }
            write_update(loc, link_payload(*target, key)); // Throws
            return;
        }
        Mixed value = obj.get_any(col);
        if (col.get_type() == col_type_Mixed && value.is_type(type_List)) {
            write_clear(loc, sync::Instruction::CollectionType::List); // Throws
            Lst<Mixed> list = obj.get_list<Mixed>(col);
            write_mixed_list(list, loc); // Throws
            return;
        }
        if (col.get_type() == col_type_Mixed && value.is_type(type_Dictionary)) {
            write_clear(loc, sync::Instruction::CollectionType::Dictionary); // Throws
            Dictionary dict = obj.get_dictionary(col);
            write_dictionary(dict, table, col, loc); // Throws
            return;
        }
        write_update(loc, as_payload(table, col, value)); // Throws
    }

    // The elements of a list in a Mixed, which may be lists and dictionaries
    // themselves
    void write_mixed_list(Lst<Mixed>& list, const Location& loc)
    {
        const Table& table = *list.get_table();
        ColKey col = list.get_col_key();
        for (std::size_t i = 0; i < list.size(); ++i) {
            Mixed value = list.get(i);
            write_array_insert(loc, i, as_payload(table, col, value)); // Throws
            if (value.is_type(type_List)) {
                Lst<Mixed> nested(list, list.get_key(i));
                write_mixed_list(nested, loc.child(i)); // Throws
            }
            else if (value.is_type(type_Dictionary)) {
                Dictionary nested(list, list.get_key(i));
                write_dictionary(nested, table, col, loc.child(i)); // Throws
            }
        }
    }

    void write_dictionary(Dictionary& dict, const Table& table, ColKey col, const Location& loc)
    {
        ConstTableRef target;
        if (col.get_type() == col_type_Link)
            target = table.get_opposite_table(col);
        for (std::size_t i = 0; i < dict.size(); ++i) {
            auto [key, value] = dict.get_pair(i);
            Location elem = loc.child(m_encoder.intern_string(key.get_string())); // Throws
            if (target && target->is_embedded()) {
                if (value.is_null()) {
                    write_update(elem, sync::Instruction::Payload{}); // Throws
                    continue;
                }
                write_update(elem, sync::Instruction::Payload::ObjectValue{}); // Throws
                write_properties(dict.get_object(key.get_string()), elem);     // Throws
                continue;
            }
            write_update(elem, as_payload(table, col, value)); // Throws
            if (value.is_type(type_List)) {
                Lst<Mixed> nested(dict, dict.build_index(key));
                write_mixed_list(nested, elem); // Throws
            }
            else if (value.is_type(type_Dictionary)) {
                Dictionary nested(dict, dict.build_index(key));
                write_dictionary(nested, table, col, elem); // Throws
            }
        }
    }
};

Mixed as_mixed(const std::variant<std::monostate, std::int64_t, std::string, ObjectId, UUID>& pk)
{
    return std::visit(
        [](const auto& value) -> Mixed {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return Mixed{};
            }
            else if constexpr (std::is_same_v<T, std::string>) {
                return Mixed{StringData{value}};
            }
            else {
                return Mixed{value};
            }
        },
        pk);
}

std::variant<std::monostate, std::int64_t, std::string, ObjectId, UUID> from_mixed(Mixed pk)
{
    if (pk.is_null())
        return std::monostate{};
    switch (pk.get_type()) {
        case type_Int:
            return pk.get<std::int64_t>();
        case type_String:
            return std::string{pk.get<StringData>()}; // Throws
        case type_ObjectId:
            return pk.get<ObjectId>();
        case type_UUID:
            return pk.get<UUID>();
        default:
            break;
    }
    REALM_UNREACHABLE();
}

} // unnamed namespace


FlxDownloadFilter::FlxDownloadFilter(Transaction& tr, const FlxQuerySet* old_set, const FlxQuerySet& new_set)
    : m_tr(tr)
{
    auto add_class = [&](const FlxQuerySet::ClassQuery& query) -> Class& {
        Class& cls = m_classes[query.class_name]; // Throws
        cls.class_name = query.class_name;
        cls.table = query.table;
        return cls;
    };
    if (old_set) {
        for (const FlxQuerySet::ClassQuery& query : old_set->get_classes()) {
            Class& cls = add_class(query); // Throws
            cls.old_query = &query;
            ConstTableRef table = tr.get_table(query.table);
            for (ColKey col : query.columns)
                cls.old_columns.emplace(table->get_column_name(col)); // Throws
        }
    }
    for (const FlxQuerySet::ClassQuery& query : new_set.get_classes()) {
        Class& cls = add_class(query); // Throws
        cls.new_query = &query;
    }
}


auto FlxDownloadFilter::find_class(const sync::Changeset& changeset, InternString table) -> Class*
{
    StringData name = changeset.get_string(table);
    auto i = m_classes.find(std::string_view{name.data(), name.size()});
    return (i == m_classes.end() ? nullptr : &i->second);
}


auto FlxDownloadFilter::find_class(const sync::Changeset& changeset, InternString table) const -> const Class*
{
    return const_cast<FlxDownloadFilter*>(this)->find_class(changeset, table);
}


auto FlxDownloadFilter::get_primary_key(const sync::Changeset& changeset,
                                        const sync::Instruction::PrimaryKey& pk) -> PrimaryKey
{
    return mpark::visit(
        [&](const auto& value) -> PrimaryKey {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, mpark::monostate>) {
                return std::monostate{};
            }
            else if constexpr (std::is_same_v<T, InternString>) {
                return std::string{changeset.get_string(value)}; // Throws
            }
            else {
                return value;
            }
        },
        pk);
}


void FlxDownloadFilter::scan(const sync::Changeset& changeset)
{
    for (const sync::Instruction* instr : changeset) {
        if (!instr)
            continue;
        instr->visit([&](const auto& i) {
            using T = std::decay_t<decltype(i)>;
            if constexpr (std::is_base_of_v<sync::Instruction::ObjectInstruction, T>) {
                Class* cls = find_class(changeset, i.table);
                if (!cls)
                    return;
                Object& object = cls->objects[get_primary_key(changeset, i.object)]; // Throws
                if constexpr (std::is_base_of_v<sync::Instruction::PathInstruction, T>) {
                    if (cls->old_query) {
                        StringData field = changeset.get_string(i.field);
                        if (cls->old_columns.count(std::string_view{field.data(), field.size()}) > 0)
                            object.unstable = true;
                    }
                }
                else {
                    // CreateObject or EraseObject
                    object.unstable = true;
                }
            }
        });
    }
}


void FlxDownloadFilter::decide()
{
    m_to_write.clear();
    m_num_written = 0;
    for (auto& [class_name, cls] : m_classes) {
        TableRef table = m_tr.get_table(cls.table);
        for (auto& [pk, object] : cls.objects) {
            ObjKey key = table->find_primary_key(as_mixed(pk));
            Obj obj;
            if (key)
                obj = table->get_object(key);
            bool want = (obj && cls.new_query && cls.new_query->query.eval_object(obj));
            // A stable object has existed since the beginning
            bool known = (!cls.old_query || !object.unstable);
            bool has = (known && obj && cls.old_query && cls.old_query->query.eval_object(obj));
            if (known && has == want) {
                object.action = (want ? Action::forward : Action::drop);
            }
            else {
                object.action = (want ? Action::write : Action::erase);
                m_to_write.push_back({&cls, &pk, object.action}); // Throws
            }
        }

        // With other queries, the objects that the download does not touch,
        // and that the client is to have but does not have, or the reverse.
        // They are stable, so the client has those that match the old query.
        bool same_queries =
            (cls.old_query && cls.new_query &&
             (cls.old_query == cls.new_query || cls.old_query->query_string == cls.new_query->query_string));
        if (same_queries)
            continue;
        auto add_untouched = [&](const FlxQuerySet::ClassQuery& query, const FlxQuerySet::ClassQuery* other,
                                 Action action) {
            TableView view = query.query.find_all(); // Throws
            for (std::size_t i = 0; i < view.size(); ++i) {
                Obj obj = view.get_object(i);
                if (other && other->query.eval_object(obj))
                    continue;
                auto [j, inserted] = cls.objects.try_emplace(from_mixed(obj.get_primary_key())); // Throws
                if (!inserted)
                    continue; // Touched
                j->second.action = action;
                m_to_write.push_back({&cls, &j->first, action}); // Throws
            }
        };
        if (cls.new_query)
            add_untouched(*cls.new_query, cls.old_query, Action::write); // Throws
        if (cls.old_query)
            add_untouched(*cls.old_query, cls.new_query, Action::erase); // Throws
    }
}


bool FlxDownloadFilter::filter(sync::Changeset& changeset) const
{
    bool any_left = false;
    for (auto it = changeset.begin(); it != changeset.end();) {
        const sync::Instruction* instr = *it;
        if (!instr) {
            ++it;
            continue;
        }
        bool keep = instr->visit([&](const auto& i) {
            using T = std::decay_t<decltype(i)>;
            if constexpr (std::is_base_of_v<sync::Instruction::ObjectInstruction, T>) {
                const Class* cls = find_class(changeset, i.table);
                if (!cls)
                    return false;
                auto j = cls->objects.find(get_primary_key(changeset, i.object));
                // Every object was seen by scan()
                REALM_ASSERT(j != cls->objects.end());
                return j->second.action == Action::forward;
            }
            else {
                // Schema instruction
                return true;
            }
        });
        if (keep) {
            any_left = true;
            ++it;
        }
        else {
            it = changeset.erase_stable(it);
        }
    }
    return any_left;
}


bool FlxDownloadFilter::write_objects(sync::ChangesetEncoder& encoder, std::size_t max_size)
{
    ObjectWriter writer{encoder, m_tr};
    while (m_num_written < m_to_write.size()) {
        if (encoder.buffer().size() >= max_size)
            return false;
        const ToWrite& entry = m_to_write[m_num_written];
        TableRef table = m_tr.get_table(entry.cls->table);
        Mixed pk = as_mixed(*entry.primary_key);
        if (entry.action == Action::write) {
            writer.write(table->get_object(table->find_primary_key(pk))); // Throws
        }
        else {
            writer.erase(*table, pk); // Throws
        }
        ++m_num_written;
    }
    return true;
}


std::optional<std::string> _impl::find_object_change(const sync::Changeset& changeset)
{
    for (const sync::Instruction* instr : changeset) {
        if (!instr)
            continue;
        std::optional<std::string> class_name;
        instr->visit([&](const auto& i) {
            using T = std::decay_t<decltype(i)>;
            if constexpr (std::is_base_of_v<sync::Instruction::ObjectInstruction, T>)
                class_name = std::string{changeset.get_string(i.table)}; // Throws
        });
        if (class_name)
            return class_name;
    }
    return std::nullopt;
}
