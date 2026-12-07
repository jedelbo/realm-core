# Sync: classes, ownership and lifetime

This covers how a synced Realm is wired up in this repo, from the SDK-facing `App` down to
the WebSocket. There are two layers, and both are now in this repository:

- **Object Store sync layer**: `src/realm/object-store/sync/`. Contains `App`, `User`, `SyncManager` and `SyncSession`.
  It decides *when* to sync. It handles tokens, stop policy, client reset and FLX/PBS migration,
  and holds the SDK-facing state.
- **Sync engine**: `src/realm/sync/` (`client.{hpp,cpp}`, `noinst/client_impl_base.{hpp,cpp}`,
  `network/`). Contains `sync::Client` / `sync::Session` and the classes behind them: `ClientImpl`,
  `SessionWrapper`, `Connection` and `SessionImpl`. It decides *how* to sync: the protocol, changesets and the
  event loop.

---

## 1. Cast of classes

### Object Store layer

| Class | File | Role | Cardinality |
|---|---|---|---|
| `app::App` | `app.{hpp,cpp}` | Root object the SDK holds. Owns the file manager, the metadata store and **its own `SyncManager`**. Does the HTTP/auth work (login, token refresh, location and sync route discovery) through the SDK-supplied `GenericNetworkTransport`. Keeps a registry of live users as **raw** pointers. | 1 per (app_id, base_url) if cached (`s_apps_cache`). Otherwise any number. |
| `SyncFileManager` | `impl/sync_file.{hpp,cpp}` | Path policy for user and Realm files, the metadata dir and the recovery dir. Deletes and copies files. | 1 per `App` |
| `app::MetadataStore` | `impl/app_metadata.{hpp,cpp}` | Persists users (tokens, state, device id, Realm paths) and pending file actions in a local metadata Realm. **At creation it runs pending file actions and deletes the files of `Removed` users.** | 1 per `App` |
| `SyncUser` | `sync_user.hpp` | Abstract interface that the sync layer needs from a user: tokens, state (`LoggedOut` / `LoggedIn` / `Removed`), `sync_manager()`, `request_access_token()`, `request_log_out()`, `create_file_action()`, `track_realm()`. | – |
| `app::User` | `app_user.{hpp,cpp}` | The concrete `SyncUser`. **Holds `shared_ptr<App>`**. Created on demand by `App::get_user_for_id` from metadata. When its data changes (login, logout, token), it tells `SyncManager::update_sessions_for`. | 1 live object per user id while anyone holds it |
| `SyncManager` | `sync_manager.{hpp,cpp}` | Per-App registry of `SyncSession`s keyed by path. Owns the lazily created `_impl::SyncClient`. Holds the client config and the current sync route (WebSocket URL), which comes from `App`'s location discovery. **No longer a singleton, and no longer owns users.** | 1 per `App` |
| `_impl::SyncClient` | `impl/sync_client.hpp` | Owns the `SyncSocketProvider` (by default `DefaultSocketProvider`, which **owns the event loop thread**), the `sync::Client`, and on Apple the reachability observer. Creates `sync::Session`s. | 0..1 per `SyncManager` |
| `SyncConfig` | `../../sync/config.hpp` | Value type: `shared_ptr<SyncUser>`, partition or FLX flag, stop policy (default **`AfterChangesUploaded`**), error handler, client reset mode and callbacks, SSL/proxy settings and so on. Held as `shared_ptr` in `RealmConfig::sync_config`. | per config |
| `SyncSession` | `sync_session.{hpp,cpp}` | State machine for syncing **one Realm file (keyed by path)**. Owns **a `DBRef`**, the FLX `SubscriptionStore`, the `MigrationStore`, the progress and connection-state notifiers, and at most one `sync::Session`. Handles tokens, stop policy, errors and client reset (including downloading a fresh copy). | 1 per synced path per `SyncManager` |
| `SyncSession::ExternalReference` | `sync_session.cpp` | A token meaning "someone outside sync wants this session". When the last one goes away, `close()` runs and the stop policy applies. | 0..1 per session |
| `RealmCoordinator` | `../impl/realm_coordinator.{hpp,cpp}` | Per-path coordinator for all `Realm` instances. Opens the `DB`, or **reuses the DB of a lingering `SyncSession`**. Holds the external reference. Revives the session when a Realm is opened. | 1 per open path |
| `AsyncOpenTask` | `async_open_task.{hpp,cpp}` | Holds a coordinator and a session while waiting for the initial download, then hands over a Realm. | transient |

### Sync engine layer

| Class | File | Role | Lifetime / owner |
|---|---|---|---|
| `sync::Client` | `client.{hpp,cpp}` | A pimpl wrapper. Owns `unique_ptr<ClientImpl>`. | Owned by `SyncClient` |
| `ClientImpl` | `noinst/client_impl_base.hpp` | Runs everything on the event loop through the socket provider (`post`, timers, triggers). Owns `ServerSlot`s (one per `ServerEndpoint`), each holding the `Connection`s for that endpoint. Holds the queues of session wrappers waiting to be actualized or finalized. | Owned by `sync::Client` |
| `sync::Session` | `client.hpp` | A thin handle that holds a **raw pointer to `SessionWrapper` which owns one reference**. Its destructor calls `abandon()`. | Owned by `SyncSession::m_session` |
| `SessionWrapper` | `client.cpp` | The thread-safe front of a session. Ref-counted (`bind_ptr`). Holds the `DBRef`, its config, the completion handlers and progress state. It is a `DB::CommitListener`. Goes through **actualize → force_close → finalize** on the event loop. | Shared by the `sync::Session` handle and the `ClientImpl` work queues. Freed when both are done with it |
| `ClientImpl::Connection` | `noinst/client_impl_base.{hpp,cpp}` | One WebSocket (`WebSocketInterface` from the socket provider). Handles reconnect and backoff, ping/pong and linger. **Owns its `SessionImpl`s** (`map<session_ident, unique_ptr<Session>>`). | Owned by `ClientImpl::ServerSlot` |
| `ClientImpl::Session` / `SessionImpl` | `noinst/client_impl_base.*`, `client.cpp` | Protocol state for one file on one connection: BIND/IDENT/UPLOAD/DOWNLOAD/MARK, integration, FLX bootstrap. States: `Unactivated → Active → Deactivating → Deactivated`. | Owned by `Connection`. Holds `SessionWrapper&` |
| `SyncSocketProvider` / `DefaultSocketProvider` | `socket_provider.hpp`, `network/default_socket.*` | Event loop, timers and WebSocket factory. The default provider owns `network::Service` and the **event loop `std::thread`**, which starts in its constructor. An SDK can provide its own, in which case the SDK owns the loop. | `shared_ptr`, held by `SyncClient` and `ClientImpl` |

---

## 2. Ownership graph

`══►` strong (`shared_ptr` / `unique_ptr` / `bind_ptr` / by value), `--►` weak, `··►` raw pointer or reference

```
s_apps_cache (static, CacheMode::Enabled) ══► App
SDK ══► App, ══► User, ══► Realm, (optionally) ══► SyncSession external ref

App
 ├══► SyncFileManager
 ├══► MetadataStore ── metadata Realm
 ├══► shared_ptr<SyncManager>
 └··► map<user_id, User*>   m_users           (registry only; User unregisters itself in ~User)

User ══► shared_ptr<App>                       (set to null on Removed: detach_and_tear_down)

SyncManager
 ├══► unique_ptr<_impl::SyncClient>            (lazy, on first get_session)
 │      ├══► shared_ptr<SyncSocketProvider> ══► event-loop std::thread (default provider)
 │      ├══► sync::Client ══► ClientImpl
 │      │                       ├══► shared_ptr<SyncSocketProvider>
 │      │                       ├══► ServerSlot[endpoint] ══► Connection(s)
 │      │                       │                               ├══► WebSocketInterface
 │      │                       │                               └══► SessionImpl(s) ··► SessionWrapper&
 │      │                       └══► bind_ptr<SessionWrapper> in unactualized / abandoned stacks (transient)
 │      └══► NetworkReachabilityObserver ──► weak_ptr<SyncManager>  (Apple)
 └══► map<path, shared_ptr<SyncSession>>   m_sessions   ("internal" ref)

SyncSession
 ├══► RealmConfig m_config ══► shared_ptr<SyncConfig> ══► shared_ptr<SyncUser> ══► App ══► SyncManager   (!)
 ├══► m_original_sync_config / m_migrated_sync_config (same user)
 ├══► DBRef m_db
 ├══► SubscriptionStore (FLX), MigrationStore
 ├══► DBRef m_client_reset_fresh_copy           (during client reset only)
 ├══► unique_ptr<sync::Session> m_session ──(owns +1 ref)──► SessionWrapper
 │                                                              ├══► DBRef           (until finalize)
 │                                                              ├══► SubscriptionStore, MigrationStore (until force_close)
 │                                                              └··► ClientImpl&
 ├··► _impl::SyncClient& m_client
 ├··► SyncManager* m_sync_manager               (nulled by ~SyncManager via detach_from_sync_manager)
 └--► weak_ptr<ExternalReference>

ExternalReference ══► shared_ptr<SyncSession>

Realm ══► RealmCoordinator ══► DBRef, ══► shared_ptr<SyncSession> (external ref, aliasing)
static map<path, weak_ptr<RealmCoordinator>>
```

### Internal and external references (same as before)

There is still one real control block, held by `SyncManager::m_sessions`, by each
`ExternalReference` and by temporary `shared_from_this()` copies. Callers outside sync
(`RealmCoordinator`, the SDK, and `get_session` / `get_existing_session` / `get_all_sessions*`)
get an **aliasing** `shared_ptr` whose count belongs to the `ExternalReference`.
When the last external reference goes away, `did_drop_external_reference()` → `close()` runs
according to the stop policy. The internal count decides when the object is freed: after
`SyncManager::unregister_session` removes it from the map.

`unregister_session` leaves a session in the map if it still has an external reference.
This happens, for example, when a user is logged out while a Realm is still open.

### Who keeps the file open

The `DB` is now shared by three owners, and the file closes only when the last one lets go:
`RealmCoordinator` (while any `Realm` is open), `SyncSession::m_db` (while the session object
exists), and `SessionWrapper::m_db` (until `finalize()` on the event loop).
`DB::claim_sync_agent()` / `release_sync_agent()` in `actualize` and `finalize` ensure that
only one sync session per file is active, across processes too. Use
`SyncSession::shutdown_and_wait()` or `SyncManager::wait_for_sessions_to_terminate()` when
you need the file to be closed, for example before deleting it.

### Ownership cycle

`SyncManager ══► SyncSession ══► SyncConfig ══► User ══► App ══► SyncManager` is a **strong
cycle** while a session is registered. It is broken in three ways: the session is unregistered (it
goes Inactive or Paused and has no external reference), the user is detached (`Removed` →
`User::m_app = nullptr`), or a test calls `tear_down_for_testing`. One consequence is that `~App` / `~SyncManager`
cannot run while a `LiveIndefinitely` session, or one that is still `Dying`, exists for a user of that App.

---

## 3. Creation order

### 3.1 App setup

1. The SDK calls `App::get_app(CacheMode, AppConfig)`, which hits the cache or calls `make_app`. The `App` constructor
   then does the following, in member order:
   1. `SyncFileManager(config)`
   2. `create_metadata_store(config, fm)` opens the metadata Realm, **runs pending file actions**, and
      deletes Realms that belong to `Removed` users.
   3. `SyncManager::create(config.sync_client_config)` creates the logger only. **No client and no thread yet.**
   4. `configure_route(...)` and `m_sync_manager->set_sync_route(generated, verified=false)`.
2. Client knobs on `SyncManager` and what happens to them after the client exists (it is created at the first `get_session`):
   - `set_logger_factory` and `set_session_multiplexing` **throw**.
   - `set_log_level` still takes effect on the existing logger.
   - `set_user_agent` and `set_timeouts` only update `m_config`. The running client never sees the change.

### 3.2 Users

3. Login (`App::log_in_with_credentials`): HTTP through the transport → `MetadataStore::create_user` →
   `get_user_for_id` → `User::make(shared_from_this(), id)`. The constructor registers the raw pointer in
   `App::m_users`. The location request also updates the sync route on `SyncManager` and marks it verified.
   Users restored from metadata are only created as objects when the SDK asks for them (`current_user`,
   `all_users`, …).

### 3.3 Opening a synced Realm

4. `Realm::get_shared_realm(config)` → `RealmCoordinator::get_coordinator(path)` → `get_realm` → `open_db()`:
   1. If `sync_config` is set: `user->sync_manager()->get_existing_session(path)`. If a session
      **outlived its previous coordinator** (it is `Dying`, or the SDK still holds it), take an external
      reference and **reuse its `DB`**, then go to step 5.
   2. Otherwise: `DB::create(path, ClientReplication history)`.
   3. `init_external_helpers()`: this throws if the user is `Removed`. It calls
      `SyncManager::get_session(db, config)`:
      - `get_sync_client()` → **lazily creates `_impl::SyncClient`**: socket provider (the default
        one **starts the event loop thread**) → `sync::Client` / `ClientImpl` → reachability observer.
      - Under `m_session_mutex`: if a session exists for the path, return an external reference to it. Otherwise
        call `SyncSession::create(client, db, config, this)`. The new session is **`Inactive`** and has **no
        `sync::Session`**. Its constructor creates the `MigrationStore`, plus the `SubscriptionStore` for FLX. The session goes into
        `m_sessions` and an external reference is returned.
      - **`get_session` does not start syncing.**
   4. `ExternalCommitHelper`, and the coordinator registers itself as a `DB` commit listener.
5. `Realm::make_shared_realm(...)`, then:
   `if (m_sync_session && user->is_logged_in()) m_sync_session->revive_if_needed();`
6. `SyncSession::do_revive()` (from `Inactive` or `Dying`):
   - If the access token is still good → `become_active()` → `create_sync_session()`.
   - Otherwise → `WaitingForAccessToken`. The state lock is released, then
     `user->request_access_token(handle_refresh(...))` runs: an HTTP refresh through `App`. Its completion
     (on the transport's thread) calls `update_access_token()` → `become_active()`.
     A non-fatal refresh error also moves the session to `Active` with the old token. A 401, a client error or a permanent
     redirect leads to `handle_bad_auth` → `user->request_log_out()` + the error handler.
7. `SyncSession::create_sync_session()` builds `sync::Session::Config` from the user (access token, user
   id), the `SyncManager` sync route (decomposed into protocol, host, port and path) and the `SyncConfig`
   (SSL, proxy, headers, client reset config). It installs **progress** and **connection-state/error**
   callbacks, each capturing `weak_self`. Then:
   `m_client.make_session(db, sub_store, migration_store, cfg)` → `sync::Session` → `new SessionWrapper`
   (starts at +1 retain, held through the raw pointer) → `ClientImpl::register_unactualized_session_wrapper`
   → triggers the event loop.
8. On the **event loop**, `actualize_and_finalize_session_wrappers()` handles abandoned wrappers first,
   then `SessionWrapper::actualize()`:
   `DB::claim_sync_agent()` → add the commit listener → `ClientImpl::get_connection(ServerEndpoint)`.
   With multiplexing, this **reuses** an existing connection for the same endpoint
   (protocol, host, port, **user id**, PBS/FLX mode, verified), except when a proxy is configured.
   Without multiplexing it creates a new connection per session. Then: create a `SessionImpl` owned by the
   `Connection` → `conn.activate()` if the connection is new (opens the WebSocket through the provider).

### 3.4 Steady state

- **Local commits**: `DB` commit listener → `SessionWrapper::on_commit` → upload is scheduled on the loop.
  `RealmCoordinator::commit_write` also calls `SyncSession::nonsync_transact_notify` (progress
  bookkeeping, then `sync::Session::nonsync_transact_notify` in `Active` / `WaitingForAccessToken`).
- **Downloads** are integrated on the event loop into the shared `DB`. `RealmCoordinator`, as a
  commit listener, wakes the notifier thread, and the `Realm`s refresh.
- **Token refresh**: either the user's data changes (`User::update_backing_data` →
  `SyncManager::update_sessions_for` → `update_access_token` → `sync::Session::refresh`), or the
  engine reports an auth error, which leads to a refresh through `request_access_token`.
- **Location / redirect**: `restart_session()` drops the `sync::Session` and creates a new one with
  the new sync route. Completion waiters are kept.

---

## 4. `SyncSession` state machine

```
                         revive_if_needed / resume / update_access_token
   (initial) INACTIVE ────────────────────────────────────────────┐
       ▲  ▲                                   token ok?            │
       │  │                       ┌──── yes ───────────────────────┤
       │  │                       ▼                                ▼ no
       │  │                    ACTIVE ◄── token refreshed ── WAITING_FOR_ACCESS_TOKEN
       │  │   close(Immediately) │  ▲                              │
       │  ├──────────────────────┤  │ revive                       │ close / force_close
       │  │  close(AfterChanges  ▼  │                              │
       │  │       Uploaded)     DYING ─────────────────────────────┤
       │  └── upload complete ───┘  (no sync::Session → straight to INACTIVE)
       │
       └── force_close (logout / user removed) from ACTIVE, DYING, WAITING
  pause() from any state → PAUSED ── resume() ──► (revive path)
```

There is no `Error` state any more. Fatal errors move the session to `Inactive`, and possibly
schedule a file action. Client resets are handled inside the session, by downloading a fresh copy and
then `do_restart_session`.

What happens on entering each state:
- **Active** (`become_active`): `create_sync_session()` (a no-op if the `sync::Session` still exists,
  as it does when coming from `Dying`), then re-register queued completion callbacks.
- **Dying** (`become_dying`): if there is no `sync::Session`, go straight to Inactive. Otherwise
  `async_wait_for_upload_completion`, guarded by `weak_from_this()` + `m_death_count`.
- **Inactive / Paused** (`do_become_inactive`): set the connection state to Disconnected, take the
  completion callbacks, **`m_session = nullptr`** (→ `sync::Session::abandon`), and
  **`m_sync_manager->unregister_session(path)` while still holding `m_state_mutex`**. Then
  unlock, fire the connection callbacks, cancel FLX subscription waiters, and fail the completion callbacks
  with `OperationAborted`.
- `close()` in `Inactive` / `Paused` also unregisters, so the `DBRef` is not held by a
  session nobody wants.

---

## 5. Teardown and lifetime

### Closing Realms

1. The last `Realm` goes away → the `RealmCoordinator` is destroyed → it drops its external reference (and its
   `DBRef`).
2. `~ExternalReference` → `did_drop_external_reference()` → `close()`:
   - `AfterChangesUploaded` (**default**) → `Dying`. The session, its `DB` and its `sync::Session`
     stay alive until the upload completes, then the session becomes `Inactive`. Opening the Realm again
     during that time reuses the same session and `DB` (§3.3 step 4.1), and `revive_if_needed` moves it back to `Active`.
   - `Immediately` → `Inactive`.
   - `LiveIndefinitely` → keeps running.
   - `WaitingForAccessToken` → always `Inactive` right away.
3. `Inactive` → unregistered → `SyncManager` erases its internal reference outside its lock →
   `~SyncSession` drops its `DBRef`, the stores, and the config (and with it the user, App and so on).
4. Meanwhile `~sync::Session` → `abandon()` → `ClientImpl::register_abandoned_session_wrapper`:
   - If the wrapper was not yet actualized → `finalize_before_actualization()` right away.
   - Otherwise it is queued. On the loop, `finalize()` → `force_close()`
     (`Connection::initiate_session_deactivation`, the commit listener is removed, pending waits are
     aborted) → `release_sync_agent()` → **drop `DBRef`**. The `SessionImpl` goes through
     `Deactivating → Deactivated` and is removed from the `Connection`. The wrapper is freed when the
     last `bind_ptr` is released.
5. A `Connection` with no sessions becomes idle. After `connection_linger_time` it disconnects voluntarily and
   is removed from its `ServerSlot`. The slot keeps the `ReconnectInfo` (backoff state). With one connection
   per session, the linger time is 0.

So **the file closes asynchronously**. Destroying the last `Realm` does not mean the file is closed.

### Logout / login / removal

- **Logout**: `App::log_out` → `MetadataStore::log_out` → `User::update_backing_data` →
  `SyncManager::update_sessions_for(LoggedIn → LoggedOut)` → `force_close()` on the user's sessions
  → `Inactive` with `sync::Session` destroyed. Sessions that still have an external reference stay in
  `SyncManager`.
- **Login again**: `update_sessions_for(... → LoggedIn)` with a new token →
  `update_access_token()` → `do_revive` from `Inactive`. Without a token, it calls `revive_if_needed()`.
- **Removed** (`remove_user`, `delete_user`, or logout of an anonymous user): `User::detach_and_tear_down()` clears
  the tokens, **sets `m_app = nullptr`**, force-closes the sessions and unregisters from `App`. The `MetadataStore`
  schedules deletion of the user's files (on the next launch, or immediately for `delete_user`). Opening a Realm for a
  removed user throws `ClientUserNotFound`.
- **Server requests logout** (bad auth): `SyncSession::handle_bad_auth` → `user->request_log_out()`.

### App / SyncManager teardown

`~App` → `~SyncManager`: swap out `m_sessions`, call `detach_from_sync_manager()` on each session
(`shutdown_and_wait()` + `m_sync_manager = nullptr`), then `SyncClient::stop()` (`Client::shutdown`).
`~SyncClient` destroys its members in reverse order: the reachability observer, then `sync::Client` →
`~ClientImpl::shutdown_and_wait()` (drains connections on the loop and **asserts there are no wrappers left
unactualized or abandoned**), then the socket provider → `~DefaultSocketProvider` stops and joins the
event loop thread. See §2 for why this rarely happens while sessions are still live.
Tests use `SyncManager::tear_down_for_testing()`, which closes all sessions, waits up to 5 s, asserts that none are left, and
then destroys the client.

---

## 6. Threads

| Thread | What runs there |
|---|---|
| SDK threads | `App` calls, `Realm` open, commit and close, `get_session`, `revive_if_needed` / `close` / `pause` / `resume`, external-reference drops → stop policy, logout → `update_sessions_for`. |
| **Event loop** (`DefaultSocketProvider::m_thread`, or the SDK's own provider) | All work in `ClientImpl`, `Connection`, `SessionImpl` and `SessionWrapper`: actualize and finalize, WebSocket I/O, integration of downloads, uploads. Every engine callback runs here: progress (`handle_progress_update`), connection state and errors (`update_connection_state`, `handle_error` → SDK error handler, client reset), completion waits, the `Dying → Inactive` step, FLX subscription state changes. |
| HTTP transport callbacks (SDK's `GenericNetworkTransport`) | Login, the completion of an access token refresh (`handle_refresh` → `update_access_token` / `become_active` → `create_sync_session`), location updates. |
| `RealmCoordinator` notifier thread | Not specific to sync. It is woken by commits, including integrated downloads. |
| Reachability (Apple) | `SyncManager::reconnect()` → `handle_reconnect()` → `cancel_reconnect_delay()`. |

---

## 7. Locks

The code uses `util::CheckedMutex` with Clang thread-safety annotations (`REQUIRES`, `GUARDED_BY`).

- `SyncManager`: `m_mutex` (client, config, logger, sync route) and `m_session_mutex` (`m_sessions`).
- `SyncSession`: `m_state_mutex` (state, `m_session`, waiters, stores, `m_sync_manager`),
  `m_config_mutex` (config, server URL), `m_connection_state_mutex`, `m_external_reference_mutex`.
- `ClientImpl`: `m_mutex` (the wrapper stacks and the stopped flag) and `m_drain_mutex`.

The orders that can be observed in the code:
- `did_drop_external_reference`: `m_state_mutex` → `m_external_reference_mutex`.
- `do_become_inactive` / `close()` in Inactive or Paused: **`m_state_mutex` → `SyncManager::m_session_mutex`**
  (through `unregister_session`) → `m_external_reference_mutex`.
- `SyncManager::reconnect`: **`m_session_mutex` → `m_state_mutex`** (`handle_reconnect`). This is the
  reverse of the previous order. See §8.
- `SyncManager::update_sessions_for` / `close_all_sessions` / `~SyncManager` copy or swap the
  session list before they call into sessions, so they avoid holding `m_session_mutex` at that point.

---

## 8. Observations (from reading the code)

1. **Lock-order inversion between `SyncManager::reconnect()` and session teardown.** `reconnect()`
   holds `m_session_mutex` while it takes each session's `m_state_mutex`. `do_become_inactive()`, and
   `close()` in Inactive or Paused, hold `m_state_mutex` while `unregister_session()` takes
   `m_session_mutex`. A reachability event (Apple) or an SDK `reconnect()` call that coincides with a
   session going inactive on another thread can therefore deadlock. Fix: copy the sessions under the lock
   and call `handle_reconnect()` after releasing it, as `update_sessions_for` does.
2. **Logout and token updates miss sessions that have no external reference.**
   `update_sessions_for` uses `get_all_sessions_for(user)`, which only returns sessions with an
   external reference. A session that is `Dying` (no Realm open, still uploading) or `LiveIndefinitely` without an
   external reference is not force-closed on logout or removal, and does not receive new tokens.
3. **Ownership cycle** `SyncManager → SyncSession → SyncConfig → User → App → SyncManager` (§2).
   Sessions that stay registered (`LiveIndefinitely`, a long `Dying`, or an `Inactive` session the SDK still holds)
   keep the whole `App` alive. `~SyncManager`'s detach logic only runs once the cycle has been broken.
4. **Client settings changed after the client exists are silently ignored**: `set_user_agent` and `set_timeouts`.
   The logger factory and multiplexing settings at least throw.
5. **A file is not closed when the `Realm` closes.** It closes after the session is unregistered *and* the
   wrapper has been finalized on the event loop (§5). Code that deletes or compacts a file must wait for this
   (`shutdown_and_wait`, `wait_for_sessions_to_terminate`, `immediately_run_file_actions`).
6. With multiplexing (the default), the `ServerEndpoint` includes the user id and the sync mode. So sessions only share a
   WebSocket when they have the same user, the same mode (PBS or FLX) and the same server. Sessions that use a proxy never share.
