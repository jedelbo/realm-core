# Sync in the Object Store: classes, ownership and lifetime

This describes the client-side sync layer in `src/sync/` and how it attaches to
`Realm` / `RealmCoordinator`. The wire protocol, connections and changeset
handling live in the external realm-sync library (`REALM_SYNC_VERSION=2.0.0-rc15`,
`<realm/sync/client.hpp>`). Here we only see its two main types:
`sync::Client` and `sync::Session`.

Note: the Object Store does **no HTTP authentication**. Getting refresh and access
tokens is the binding's job. The Object Store asks for an access token through
`SyncConfig::bind_session_handler`, and the binding returns it with
`SyncSession::refresh_access_token()`.

---

## 1. Cast of classes

| Class | File | Role | Cardinality |
|---|---|---|---|
| `SyncManager` | `sync_manager.{hpp,cpp}` | Process-wide singleton and registry. Owns the sync client, the file and metadata managers, all `SyncUser`s, and an internal strong reference to every live `SyncSession`. The entry point for bindings. | 1 per process |
| `_impl::SyncClient` | `impl/sync_client.hpp` | A thin RAII wrapper around `sync::Client`. It owns the logger, the **sync event-loop thread** (`client.run()`) and, on Apple, the network reachability observer. | 0..1, created lazily |
| `sync::Client` *(realm-sync)* | external | Event loop and connection pool. Each `sync::Session` is attached to one. | 1 per `SyncClient` |
| `SyncUser` | `sync_user.{hpp,cpp}` | One account: identity, auth server URL, refresh token, and state (`Active` / `LoggedOut` / `Error`). Holds a **non-owning (weak)** index of its sessions so it can bring them down on logout and back up on login. | 1 per (identity, auth URL), plus admin-token users |
| `SyncUserContext` | `sync_user.hpp` | Opaque binding data attached to each user, created by a factory set with `SyncUser::set_binding_context_factory`. | 0..1 per user |
| `SyncConfig` | `sync_config.hpp` | Plain value: user, `realm_url`, stop policy, bind handler, error handler, transformer, encryption key, SSL options. Held in `Realm::Config::sync_config` as a `shared_ptr<SyncConfig>`, and copied by value into `SyncSession`. | per config |
| `SyncSession` | `sync_session.{hpp,cpp}` | The Object Store state machine for syncing **one Realm file (keyed by path)**. Owns at most one `sync::Session`. Handles token flow, stop policy, errors, client-reset file actions, progress notifiers and completion waits. | 1 per synced path |
| `SyncSession::ExternalReference` | `sync_session.cpp` | A token whose existence means "someone outside the sync subsystem wants this session alive". When the last one is destroyed, `close()` runs according to the stop policy. | 0..1 per session |
| `SyncSession::State` + 5 subclasses | `sync_session.cpp` | Stateless singleton strategy objects: `WaitingForAccessToken`, `Active`, `Dying`, `Inactive`, `Error`. `SyncSession::m_state` points at one of them. | static |
| `sync::Session` *(realm-sync)* | external | The actual protocol session for one file. It opens the Realm file **itself**, with its own `SharedGroup` and client history, uploads and downloads changesets, and calls back on the sync thread. | 0..1 per `SyncSession` |
| `SyncFileManager` | `impl/sync_file.{hpp,cpp}` | Path policy: `<base>/realm-object-server/<local_uuid>/<percent-encoded url>`. Also holds the metadata dir and the recovery dir. Deletes and copies Realm files. Holds no live objects. | 1, owned by manager |
| `SyncMetadataManager` | `impl/sync_metadata.{hpp,cpp}` | Gives access to the local (non-synced, optionally encrypted) **metadata Realm**: `UserMetadata` (persisted users and tokens) and `FileActionMetadata` (pending delete or backup-then-delete for client reset). | 1, owned by manager |
| `SyncUserMetadata` / `SyncFileActionMetadata` / `SyncMetadataResults<T>` | `impl/sync_metadata.hpp` | Row accessors. Each one **holds a `SharedRealm`** to the metadata Realm, so that Realm stays open while the accessor exists. | transient |
| `RealmCoordinator` | `../impl/realm_coordinator.{hpp,cpp}` | The per-path coordinator shared by every `Realm` instance on that path. On the Object Store side, it **owns the external reference** that keeps the session alive while any `Realm` for the path is open. Connects the session's callbacks to change notifications. | 1 per open path |
| `Realm` | `../shared_realm.{hpp,cpp}` | Opens the file with `sync::make_client_history()` when `sync_config` is set. It never talks to `SyncSession` directly. | many per path |
| `Permissions` | `sync_permission.{hpp,cpp}` | Helper that opens the `__management` / `__permission` Realms (stop policy `Immediately`) and registers them on the user. | – |
| `NetworkReachabilityObserver` | `impl/apple/…` | Apple only. When the network comes back, it calls `SyncManager::shared().reconnect()`. | 0..1, owned by `SyncClient` |

---

## 2. Ownership graph

`══►` strong (`shared_ptr` / `unique_ptr` / by value), `--►` weak, `··►` raw reference

```
SyncManager::shared()   (heap-allocated, intentionally leaked; lives to process exit)
 ├══► unique_ptr<SyncFileManager>
 ├══► unique_ptr<SyncMetadataManager> ── Realm::Config for metadata Realm
 ├══► unique_ptr<_impl::SyncClient>         (lazy, first get_session())
 │      ├══► sync::Client
 │      ├══► unique_ptr<util::Logger>        (sync::Client holds Logger* into this)
 │      ├══► std::thread  ── runs client.run()
 │      └══► NetworkReachabilityObserver     (Apple)
 ├══► map<SyncUserIdentifier, shared_ptr<SyncUser>>   m_users
 ├══► map<string, shared_ptr<SyncUser>>               m_admin_token_users
 └══► map<path, shared_ptr<SyncSession>>              m_sessions   ("internal" ref)
                     │
                     ▼
               SyncSession
                 ├══► SyncConfig m_config ══► shared_ptr<SyncUser>   (session keeps its user alive)
                 ├··► _impl::SyncClient& m_client
                 ├══► unique_ptr<sync::Session>  (only while WaitingForAccessToken/Active/Dying)
                 │        └··► sync::Client      (must outlive every sync::Session!)
                 └--► weak_ptr<ExternalReference>

ExternalReference ══► shared_ptr<SyncSession>

SyncUser
 ├--► map<path, weak_ptr<SyncSession>>  m_sessions          (active)
 ├--► map<path, weak_ptr<SyncSession>>  m_waiting_sessions  (parked while logged out)
 ├--► weak_ptr<SyncSession> m_management_session / m_permission_session
 └══► shared_ptr<SyncUserContext>

Realm ══► shared_ptr<RealmCoordinator> ══► shared_ptr<SyncSession>  m_sync_session
  │                                        (an aliasing ptr whose control block is the ExternalReference)
  └── Realm::Config ══► shared_ptr<SyncConfig>

static map<path, weak_ptr<RealmCoordinator>>  s_coordinators_per_path
```

### The two kinds of `shared_ptr<SyncSession>`

The most important detail in this design is that there are **two separate reference counts** for one `SyncSession`:

1. **Internal**: the real control block, created by `new SyncSession` in
   `SyncManager::get_session`. It is held by `SyncManager::m_sessions`, by every
   `ExternalReference`, and briefly by `shared_from_this()` locks in callbacks.
2. **External**: `SyncSession::external_reference()` returns
   `shared_ptr<SyncSession>(external_reference, this)`. This is an *aliasing* pointer.
   Its refcount is that of the `ExternalReference` object, not that of the session.
   Every public API that returns a session to a binding (`get_session`,
   `get_existing_session`, `get_existing_active_session`) returns this kind.
   `RealmCoordinator::m_sync_session` also holds this kind.

When the external count drops to zero, `~ExternalReference` calls
`did_drop_external_reference()`, which calls `State::close()`. The **stop policy** then decides what happens.
The internal count decides when the C++ object is actually freed. That happens when the
session reaches `Inactive` and `SyncManager::unregister_session` erases it from `m_sessions`.

Consequences:
- If a binding holds a `shared_ptr<SyncSession>` it got from the public API, the session stays
  "wanted", even with no `Realm` open.
- `shared_from_this()` inside `SyncSession` returns an **internal** pointer. Do not hand it to
  bindings as a substitute for an external one. The error handler and the bind handler do
  receive internal pointers.
- `SyncUser`'s weak pointers are taken from the internal pointer in `register_session`.
  They track whether the object exists, not whether anyone wants it. The exception is
  management/permission sessions, which are weak pointers to an *external* reference
  (`get_existing_session`).

### Who keeps whom alive

- `SyncManager` → `SyncUser`: **for the whole process.** Users are never erased from the maps.
  The only exception is `reset_for_testing`. A logged-out user stays in the map in state `LoggedOut`.
- `SyncSession` → `SyncUser`: strong, through `m_config.user`. A session in `Error` resets
  `m_config` and drops its user.
- `SyncUser` → `SyncSession`: weak only. A user never keeps a session alive.
- `SyncSession` → `sync::Session`: unique. It is destroyed when the session enters `Inactive` or `Error`,
  and recreated in `create_sync_session()` when the session is revived.
- `SyncManager` → `SyncClient` → `sync::Client`: lives until process exit. In practice it is
  never destroyed (singleton leak), except in `reset_for_testing`. That function stops the client, clears
  `m_sessions`, and only then frees the client, because a `sync::Session` must not outlive its `sync::Client`.

---

## 3. Creation order

### 3.1 Process setup (binding, once)

1. `SyncManager::shared()`: constructed on first use.
2. **Before the first session exists**, the binding configures the client:
   `set_logger_factory`, `set_log_level`, `set_client_should_reconnect_immediately`.
   These values are read **only** when `create_sync_client()` runs, at the first `get_session`.
   Changes made after that do not reach the running client.
3. `SyncUser::set_binding_context_factory(...)`, if used. It must come before any user is created,
   and step 4 creates users.
4. `SyncManager::configure_file_system(base_path, mode, key, reset_on_error)`:
   1. Creates `SyncFileManager(base_path)`.
   2. Creates `SyncMetadataManager`, which opens or creates the metadata Realm. If that fails and
      `reset_metadata_on_error` is set, it deletes the metadata Realm and tries again.
   3. **Runs all pending `FileActionMetadata`**, which are client-reset deletes and backups left over from the last run.
      It can do this safely only now, because no synced Realm is open yet.
   4. Reads the users that are not marked for removal.
   5. Deletes the directories of users marked for removal, together with their metadata rows.
   6. *After it releases `m_file_system_mutex`*, constructs `SyncUser`s for the persisted users and
      puts them in `m_users`. The mutex must be released first because the `SyncUser` constructor calls
      `perform_metadata_update`, which takes that mutex again.

   With `MetadataMode::NoMetadata`, nothing is persisted, and a user's `local_identity` is its `identity`.

### 3.2 Login

5. The binding authenticates against the auth server and gets a refresh token.
6. `SyncManager::get_user({identity, auth_url}, refresh_token)`:
   - A new user → `make_shared<SyncUser>`. The constructor creates or updates the `UserMetadata` row, which
     also sets `local_identity` to a persisted UUID.
   - An existing user → `update_refresh_token()`. If the user was `LoggedOut`, this switches it to `Active`
     and **revives every session parked in `m_waiting_sessions`** (§5).
   - A user in `Error` → `nullptr`.
   Admin-token users are created with `get_admin_token_user*`. They are not persisted and never log out.

### 3.3 Opening a synced Realm

7. The binding builds a `Realm::Config` with `path = SyncManager::path_for_realm(user, url)`
   and `sync_config = make_shared<SyncConfig>{user, url, stop_policy, bind_handler, error_handler, ...}`.
8. `Realm::get_shared_realm(config)`
   → `RealmCoordinator::get_coordinator(path)` (finds or creates it in the static weak map)
   → `RealmCoordinator::get_realm(config)` → `set_config(config)`
   → `RealmCoordinator::create_sync_session()` (no-op if `m_sync_session` is already set). This
     checks that the encryption keys in `Realm::Config` and `SyncConfig` agree, then:
9. `SyncManager::get_session(path, sync_config)`:
   1. `get_sync_client()` → **lazily creates `_impl::SyncClient`**: logger → `sync::Client` →
      **starts the sync thread** → starts the reachability observer.
   2. Under `m_session_mutex`: if a session already exists for the path, it calls `user->register_session()` and
      returns a new or existing external reference. This is how a `Dying` session is revived.
   3. Otherwise: `new SyncSession(client, path, config)`. Its state is **`Inactive`** and it has no `sync::Session` yet.
      → stored in `m_sessions`
      → `external_reference()` is created *before* registration. If registration throws, dropping the
        external reference closes the session again.
      → `user->register_session(session)`.
10. `SyncUser::register_session`:
    - User `Active` → adds it to `m_sessions[path]`, then `session->revive_if_needed()`. Admin users
      call `bind_with_admin_token()` instead, which binds at once without the binding.
    - User `LoggedOut` → parks it in `m_waiting_sessions[path]`. The session stays `Inactive`.
    - User `Error` → ignored.
11. `SyncSession::revive_if_needed()` in state `Inactive`:
    → `create_sync_session()`: creates `sync::Session(client, path, cfg)` and installs the error, transact and
      progress callbacks. Each callback captures `this` plus a `weak_ptr`, and does nothing if the weak pointer has expired.
    → `advance_state(WaitingForAccessToken)`
    → **calls `bind_session_handler(path, config, session)` on the caller's thread**. This happens while
      `SyncManager::m_session_mutex` is still held (see §7).
12. Back in `RealmCoordinator::create_sync_session`: it installs its own sync-transact callback (→
    `m_transaction_callback` + `ExternalCommitHelper::notify_others`) and the config's
    `error_handler` on the session.
13. Only now does `Realm::make_shared_realm` open the file locally, with `sync::make_client_history(path)`.
    So the `sync::Session` exists *before* the first `Realm` instance has opened the file.
14. Later, on any thread: the binding has an access token and calls
    `session->refresh_access_token(token, server_url)`. In `WaitingForAccessToken` this does the following:
    the first time, it calls `sync::Session::bind(server_url, token)`; on later calls it calls `refresh()`.
    It then flushes queued `wait_for_*_completion` callbacks and any deferred commit notification, and moves to
    **`Active`**. If `close()` was requested while it waited (`m_deferred_close`), it now applies that close.

### 3.4 Steady state

- Local write → `RealmCoordinator::commit_write` → `SyncSession::nonsync_transact_notify(version)`
  → `sync::Session::nonsync_transact_notify` (`Active`). In `WaitingForAccessToken` the
  notification is deferred.
- Downloaded changesets are integrated by `sync::Session` on the sync thread → transact callback →
  `RealmCoordinator` → `m_transaction_callback` + cross-process notify → `Realm` instances refresh.
- `ProtocolError::token_expired` → `Active::access_token_expired` → state becomes
  `WaitingForAccessToken`, and the bind handler is called again.

---

## 4. Session state machine

```
                 register_session / revive_if_needed
      (initial) ─────────────────────────────────────┐
         │                                            ▼
         ▼              revive (creates sync::Session, calls bind handler)
     INACTIVE ─────────────────────────────────► WAITING_FOR_ACCESS_TOKEN
      ▲  ▲  ▲                                         │   ▲
      │  │  │ log_out / close(Immediately)            │   │ token_expired
      │  │  └─────────────────────────────────────────┤   │ (calls bind handler)
      │  │                         refresh_access_token│   │
      │  │                                            ▼   │
      │  │  log_out / close(Immediately)          ACTIVE ─┘
      │  └─────────────────────────────────────────  │  ▲
      │                                close(AfterChangesUploaded)   revive_if_needed
      │  upload complete / log_out / fatal err      ▼  │
      └──────────────────────────────────────────  DYING

  any state ── fatal error / bad_authentication ──► ERROR   (terminal)
```

What each state does on entry:
- **Inactive**: cancels queued completion callbacks with `operation_aborted`, **destroys
  `sync::Session`**, and calls `unregister()` → `SyncManager::unregister_session(path)`. That call erases the
  manager's internal reference *unless an external reference still exists*.
- **Dying**: `async_wait_for_upload_completion` with a weak pointer plus `m_death_count`. When the upload finishes, the session
  moves to `Inactive`, but only if it is still in that same Dying episode. Non-fatal errors are swallowed.
- **Error**: cancels waiters, destroys `sync::Session`, **resets `m_config` (dropping the
  user)**. It does *not* unregister from `SyncManager` (see §8).

`LiveIndefinitely`: `close()` in `Active` does nothing, so the session stays in `m_sessions`
until the process exits.

---

## 5. Teardown and lifetime

### Closing Realms (the normal path)

1. Every `Realm` for the path is closed or destroyed → the last `shared_ptr<RealmCoordinator>` is released.
2. `~RealmCoordinator` → `m_sync_session` (external ref) is released. If the binding holds no other
   external ref → `~ExternalReference` → `did_drop_external_reference()` → `State::close()`:
   - `Immediately` → `Inactive` → `sync::Session` destroyed → unregistered → `SyncSession`
     freed as soon as the `ExternalReference` destructor finishes. `ExternalReference` keeps the
     internal pointer alive during the call, so `this` stays valid.
   - `AfterChangesUploaded` → `Dying`. The `SyncSession` stays in `m_sessions` while the upload completes,
     then goes `Inactive` and is freed. Opening the Realm again during this time revives the same object
     (`get_session` → `register_session` → `Dying::revive_if_needed` → `Active`).
   - `LiveIndefinitely` → keeps running for the rest of the process.
   - In `WaitingForAccessToken` with a non-Immediate policy → `m_deferred_close`. The close happens after the
     token arrives. If no token ever arrives, the session waits forever.

### Logout

`SyncUser::log_out()` → state `LoggedOut` → for every live session: `session->log_out()`
(→ `Inactive`, `sync::Session` destroyed, unregistered) and move the weak pointer to
`m_waiting_sessions`. It also logs out the management and permission sessions, and marks the user
`marked_for_removal` in metadata. **The user's files are deleted at the next `configure_file_system`**,
which is normally the next app launch.

- If nothing holds an external reference, unregistering frees the `SyncSession`, and the weak pointer in
  `m_waiting_sessions` expires.
- If a `Realm` is still open (so an external reference exists), the session stays in `SyncManager` in
  `Inactive`. When the user logs in again (`get_user` → `update_refresh_token`), the session moves back to
  `m_sessions` and goes through `revive_if_needed` → `WaitingForAccessToken` → bind handler.

### Client reset and permission errors

`SyncSession::handle_error` → `update_error_and_mark_file_for_deletion` writes a
`FileActionMetadata` row (`DeleteRealm`, or `BackUpThenDeleteRealm` to the recovery dir), then calls the
binding's error handler. `user_info` carries the original path and the recovery path. The file action
runs either:
- right away, when the binding calls `SyncManager::immediately_run_file_actions(path)` *after closing
  every Realm instance for that path*, or
- at the next `configure_file_system`.

---

## 6. Threads

| Thread | Who runs there |
|---|---|
| Binding / app threads | `get_user`, `get_session`, `Realm` open/commit, `refresh_access_token`, `log_out`, external-ref drops (→ `close()`), and **the first call to `bind_session_handler`** (from `register_session` / `revive_if_needed`). |
| Sync client thread (owned by `SyncClient::m_thread`) | Every `sync::Session` callback: `handle_error` → binding `error_handler`; `handle_progress_update` → progress notifiers; sync-transact → `RealmCoordinator`; `wait_for_*_completion` callbacks; `Dying` → `Inactive`. It can also call `bind_session_handler`, when the token expires. Bindings should hand callbacks off to another thread instead of blocking this one. `g_binding_callback_thread_observer` is told when this thread is created and destroyed. |
| Reachability (Apple, run-loop) | `SyncManager::reconnect()` → `handle_reconnect()` on every session → in `WaitingForAccessToken`, calls the bind handler again. |

---

## 7. Locks

`SyncManager`:
- `m_mutex`: the client pointer, log level, logger factory and reconnect mode.
- `m_user_mutex`: `m_users`, `m_admin_token_users`.
- `m_file_system_mutex`: the file and metadata managers. `perform_metadata_update` runs the
  callback **while holding it**.
- `m_session_mutex`: `m_sessions`.

`SyncSession`: `m_state_mutex` (state and everything the state touches) and
`m_progress_notifier_mutex`. `SyncUser`: `m_mutex`.

Lock order in practice:
`SyncManager::m_session_mutex` → `SyncUser::m_mutex` → `SyncSession::m_state_mutex`.
`SyncSession::unregister()` **releases** `m_state_mutex` before it calls
`SyncManager::unregister_session`. That function takes `m_session_mutex` and then `m_state_mutex` again
(through `existing_external_reference`), so the order holds. The state code generally releases the state
lock before calling the binding (bind handler, error handler).

**Re-entrancy hazard:** `SyncManager::get_session` and `SyncManager::reconnect` call
`register_session` / `handle_reconnect` while **holding `m_session_mutex`**. Both can end up calling the
binding's `bind_session_handler` synchronously. If the bind handler calls back into
`SyncManager::get_session / get_existing_session / reconnect`, or drops the last external reference
(→ `unregister_session`), on the same thread, it deadlocks on the non-recursive mutex. Bindings
avoid this by doing the token fetch asynchronously.

---

## 8. Observations (from reading the code)

These are not fixed. They matter if you change this code:

1. **A session in `Error` is never removed from `SyncManager::m_sessions`.** `Error::enter_state` does not
   call `unregister()`. A later `get_session` for the same path returns the same dead
   session: `register_session` → `revive_if_needed` does nothing in `Error`. So the path cannot sync until
   the process restarts, which contradicts the comment "The binding must create a new session with a different
   configuration".
2. **Use after move in `Permissions::management_realm` / `permission_realm`**
   (`sync_permission.cpp`): `Realm::get_shared_realm(std::move(config))` takes `Config` by value,
   and then `user->register_management_session(config.path)` reads the moved-from (empty) path.
   As a result, the management and permission sessions are probably never registered on the user, so they are not
   logged out or revived with the user.
3. **The error and transact handlers are set without synchronization.** `RealmCoordinator::create_sync_session`
   sets `m_error_handler` / `m_sync_transact_callback` *after* `get_session` may already have
   bound the session. Meanwhile the sync thread reads them in `handle_error` / the transact callback without a
   lock. The window is small, but it is a data race. An early error can also be missed.
4. **Client configuration is frozen at the first `get_session`.** Later calls to `set_log_level` and similar functions
   do nothing to the running client.
5. **`SyncUser`s are never released.** The manager maps keep every user for the whole process, including
   logged-out ones.
6. **The bind handler can run under `SyncManager::m_session_mutex`** (§7).
7. A deferred close in `WaitingForAccessToken` waits for a token. If the binding never provides one,
   the session and its `sync::Session` stay in memory forever.
