# Architecture

This document describes how a request moves through TropiCRM and how the
main subsystems fit together. The source tree mirrors these layers; see the
layout in the [README](../README.md#repository-layout).

```
            ┌──────────────────────────── http ────────────────────────────┐
socket ───▶ │ Server (accept thread + worker pool) → Parser → Request      │
            └──────────────────────────────┬───────────────────────────────┘
                                           ▼
            ┌──────────────────────── app::Application ─────────────────────┐
            │ CORS preflight · public rate limit · metrics · error mapping │
            │ Router: method + path pattern → handler                      │
            └──────────────────────────────┬───────────────────────────────┘
                                           ▼
            ┌───────────────────────────── api ────────────────────────────┐
            │ authed(): token / API key → Principal · daily API limit      │
            │ route handlers: parse JSON, call services, shape responses   │
            └──────────────────────────────┬───────────────────────────────┘
                                           ▼
   ┌──────────────── engine ────────────────┐   ┌──────────── services ────────────┐
   │ OrgRegistry → Org (schema, users,      │   │ search · webhooks · files ·      │
   │   sharing, automation, settings, db)   │◀─▶│ reports · dashboards · bulk ·    │
   │ AccessChecker (CRUD, FLS, sharing)     │   │ outbox · templates · audit       │
   │ RecordService (save pipeline)          │   └──────────────────────────────────┘
   │ approvals · lead convert · merge       │
   └───────┬──────────────┬─────────────────┘
           ▼              ▼
   ┌── query ──┐   ┌── formula ──┐   ┌──────────── storage ────────────┐
   │ TQL parse │   │ parse, eval │   │ Database: tables, indexes, WAL, │
   │ execute   │   │ (cached)    │   │ snapshots, metadata entries     │
   └───────────┘   └─────────────┘   └─────────────────────────────────┘
```

---

## HTTP layer (`src/http`)

`http::Server` owns a listening socket, one accept thread and a
`ThreadPool` of `server.workers` threads. Each accepted connection is
handed to a worker, which loops: read bytes, feed the incremental
`http::Parser`, dispatch a complete `Request`, write the `Response`, and
repeat for keep-alive connections up to `server.keepalive_requests`.

The parser handles request lines, headers (limited to
`server.max_header_bytes`), `Content-Length` and chunked bodies (limited to
`server.max_body_bytes`). `socket.hpp` hides the POSIX/Winsock differences.

A worker waiting for request bytes polls the socket in 200 ms slices and
checks whether the server is stopping in between; `stop()` also shuts open
connections down, which wakes a blocked `recv()` on Linux but not on
Windows. Either way `stop()` doesn't wait for idle keep-alive clients.

`http::Router` matches the method and path against patterns registered at
startup. `{name}` captures one segment and `{*name}` captures the rest. A
path that matches with the wrong method yields `405`.

`http::client` is a minimal blocking HTTP/1.1 client used for webhook
delivery.

## Application (`src/app`)

`Application` builds everything from the `Config`, registers the routes and
implements `handle(Request) → Response`, which is what the server calls and
what the tests call directly (no sockets). `handle()`:

1. Answers CORS preflight requests and adds CORS headers.
2. Applies the per-address rate limit to unauthenticated endpoints
   (`/services/oauth2/`, `/services/auth/`, `/services/web2*`,
   `/services/signup`). The address is the connection's peer, or the
   `X-Forwarded-For` client when the peer is listed in
   `server.trusted_proxies`.
3. Routes the request and converts any `ApiError` into the JSON error
   format; unexpected exceptions become `500`.
4. Records metrics and an access-log line.

A maintenance thread runs every minute: it snapshots orgs whose logs have
grown past `data.snapshot_every` entries, purges expired recycle-bin
records, expires and renews contracts, runs time-based workflow actions
that are due, sends due report subscriptions, and prunes rate-limiter
buckets.

## API layer (`src/api`)

Each `*_routes.cpp` registers a group of endpoints against an
`ApiContext`, a struct of references to the shared services. Handlers that
need a user are wrapped in `authed()`, which:

* resolves the `Authorization` header to an `engine::Principal` (the user,
  their org, profile and role) through the `Authenticator`;
* rejects inactive users, suspended orgs and profiles without API access;
* counts the call against the org's daily allowance and sets
  `Sforce-Limit-Info`;
* runs a write request (any method but GET and HEAD) as one transaction on
  the caller's org, so that it either happens completely or not at all (see
  [Transactions](#transactions-srcenginetransaction)). A handler that only
  reads (running a report or dashboard, rendering an email template) or
  that manages transactions itself (composite, bulk jobs) opts out with
  `RequestTxn::Manual`.

Handlers stay thin: validate input, call the engine or a service, and turn
the result into JSON. `helpers.cpp` holds the shared pieces (error
responses, describe output, JSON body parsing).

## Tenancy and orgs (`src/engine/org.*`)

Every tenant is an `Org`:

| Member | Contents |
| --- | --- |
| `schema` | Standard objects plus the org's custom objects and fields. |
| `users` | Users, password hashes, API keys, lockout state. |
| `profiles`, `roles` | Permission sets and the role hierarchy. |
| `sharing` | Org-wide defaults, sharing rules and manual shares. |
| `automation` | Validation, workflow and assignment rules. |
| `settings` | Time zone, currency, limits, business hours, feature flags. |
| `db` | The org's `storage::Database`. |

`OrgRegistry` loads every org directory at startup, creates new orgs and
keeps a username → org index for login.

### Concurrency

Each org has a `std::shared_mutex`. Reads (queries, describes, record GETs)
take it shared; anything that changes the org takes it exclusively. Orgs
never lock each other, so tenants don't contend. Services with their own
state (search indexes, cursors, webhooks, bulk jobs) have their own
mutexes, and must not be called while holding them if they might call back
into an org. The next section lists every lock and the order they nest in.

## Which lock protects what

Every piece of state shared between threads is either immutable after
startup, guarded by exactly one mutex, or atomic. This section is the
reference; a change that adds shared state should add a row here.

### Threads

| Thread | Runs |
| --- | --- |
| HTTP accept thread | `Server::accept_loop` |
| HTTP workers (`server.workers`) | `Server::serve`: one connection at a time, every request handler |
| Webhook workers (`webhooks.workers`) | `WebhookService::run` |
| Bulk workers (2) | `BulkService::run` and `process` |
| SMTP worker (with `email.smtp_host`) | `SmtpRelay::run`: one delivery at a time |
| Maintenance thread | `Application::maintenance_loop`, once a minute |
| Main thread | startup, shutdown, and the signal flag in `main.cpp` |

### Mutexes

| Lock | Guards | Notes |
| --- | --- | --- |
| `Org::mu_` (`std::shared_mutex`, via `Org::mutex()`) | Everything in the `Org` except the atomics below: `schema`, `db` (the `Database`, its tables, indexes, metadata and `Wal`), `users`, `profiles`, `roles`, `sharing`, `settings`, `automation`, `autonumbers`, `assignment_cursor`, the org name, `schema_version()`. | Shared to read, exclusive to change anything, including changes made on a read path (login updates `last_login_at`, an API key its `last_used_at`). Always taken through `OrgReadLock`/`OrgWriteLock` (`engine/transaction.hpp`), never `mutex()` directly, so that code also works inside a transaction (below). `RecordHooks` are always called with it held. Pointers and references into org data (`FieldDef*`, `Record*`) are only valid while it is held. |
| `OrgRegistry::mu_` | `orgs_`, `usernames_` (username → org), `next_pod_`. | `reserve_username` checks and claims in one step. |
| `TokenService::mu_` | `revoked_`, `refresh_`. | The signing key and TTL are immutable. |
| `Authenticator::mu_` | `failures_` (failed-login counts and lockouts). | Settings are immutable. |
| `RateLimiter::mu_` | `buckets_`. | |
| `SearchService::mu_` | `indexes_` (every org's inverted index). | |
| `WebhookService::mu_` + `cv_` | `queue_`, `log_`, `stopping_`, `workers_`. | Released during network delivery. |
| `BulkService::mu_` + `cv_` | `jobs_`, `queue_`, `stopping_`, `next_id_`, `workers_`, and each `BulkJob`'s results (`completed_at`, `processed`, `failed`, `error`, `headers`, `success_rows`, `failed_rows`). | A job's description is fixed at creation. Its `data` changes only under `mu_` while the job is Open; once queued, only the worker touches it (reading, then freeing it). Jobs are `shared_ptr`s so a worker keeps its job alive if it is deleted. |
| `CursorStore::mu_` | `cursors_`. | |
| `Outbox::mu_` | `messages_` (a bounded queue per org), including each message's delivery `status`. | `send()` hands the message to the relay after releasing it. |
| `SmtpRelay::mu_` + `cv_`, `idle_cv_` | `pending_`, `in_flight_`, `stopping_`. | Released during the SMTP dialogue and before reporting a status to the outbox. |
| `ChangeEventService::mu_` + `cv_` | `streams_` (each org's kept events, next replay id and `changes.log`), `stopping_`. | Taken under the org lock by the record hook; readers take it alone and wait on `cv_` without any org lock. |
| `AuditTrail::mu_` | `entries_`. | |
| `RecentItems::mu_` | `items_`. | |
| `FileStore::mu_` | The in-memory file map (no data directory). | Files on disk have unique paths per attachment. |
| `LruCache::mu_` | The cache's list, map and hit counters. | Instances: the describe cache and `FormulaCache`. |
| `ThreadPool::mu_` + `cv_` | `queue_`, `stopping_`, `active_`. | Tasks run without it. |
| `Server::connections_mu_` | `open_connections_`. | `stop()` shuts these sockets down under it. |
| `Logger::mu_` | The stderr flag and log file, and serializes writes. | |
| `Application::maintenance_mu_` + `maintenance_cv_` | `stopping_`. | Maintenance itself runs without it. |

Every condition variable's predicate is changed only with its mutex held;
otherwise a waiter can miss the wakeup.

### Atomics

| Atomic | Holds | Why it isn't under a lock |
| --- | --- | --- |
| `Org::active_` | Whether the org is enabled. | Checked before the org lock is taken (logins, web forms, `authed()`). Written under the exclusive lock. |
| `ApiUsage::state_` (`Org::usage`) | Today's API call count and its day, in one word. | Counted on every request; compare-and-swap makes the day rollover and the increment one step. |
| `ids::Generator::next_` (`Org::ids`, the registry's org ids) | The next id sequence number. | Ids are handed out under shared locks too. |
| `BulkJob::state` | The job's state. | The worker checks for an abort between rows. Transitions that must not race (finishing vs. aborting) happen under `BulkService::mu_`. |
| `Server::running_` | Whether the server accepts and serves. | Polled by the accept thread and every connection. |
| `Server::requests_`, `connections_`, `next_request_id_`; `api::Metrics` counters | Counters. | |
| `Logger::level_` | The log level. | `enabled()` runs on every log call. |
| `g_stop` (`main.cpp`) | Shutdown requested. | Set from a signal handler. |

### Not shared

- **Immutable after `Application::init`:** `Config`, the router's routes, `ApiContext`, `AuthSettings`, server options and trusted proxies, service settings, `Org::id()`/`pod()`/`created_at()`.
- **Per request or per call:** `Request`, `Response`, `Principal` (it holds a *copy* of the profile), `AccessChecker`, `query::Executor`, formula contexts.
- **Per thread:** `t_workflow_depth` (workflow recursion depth), the current `OrgTransaction`, the orgs locked outside a transaction (`t_plain_locks`, for the self-deadlock check), and the `std::random_device` in `crypto.cpp`.
- **Per process:** `Application` holds `tropicrm.lock` in the data directory (`FileLock`), so a second process, such as `tropicrm-admin`, can't open the same files.
- **Thread-safe by construction:** function-local statics (`Logger::instance()`, `FormulaCache::instance()`), constant tables. Time-zone math uses `timeutil::TimeZone`; nothing calls `localtime`/`gmtime`, which share a process-wide buffer, and error texts come from `str::errno_text`, not `strerror`.

### Lock order

Locks are taken outer to inner, never the other way round:

1. **At most one `Org::mu_` at a time.** Code that visits several orgs (API-key lookup, snapshots, the recycle-bin purge, `/metrics`, search rebuilds) locks them one after another. A transaction holds its org's lock throughout, so inside one, `OrgReadLock`/`OrgWriteLock` on that org are no-ops, and on any other org they throw instead of risking a deadlock. That's why a composite's subrequests reuse the caller's principal instead of authenticating again (an API-key lookup locks every org).
2. **`Org::mu_` can be held while taking:** `OrgRegistry::mu_` (creating a user), `TokenService::mu_` (issuing or revoking tokens), `SearchService::mu_`, `WebhookService::mu_`, `Outbox::mu_`, `SmtpRelay::mu_` and `ChangeEventService::mu_` (through `RecordHooks`), `AuditTrail::mu_`, `CursorStore::mu_` (a query opening a cursor) and `LruCache::mu_` (describe and formula caches).
3. **No other nesting among service locks.** While holding any lock from step 2, or `Authenticator::mu_`, `BulkService::mu_`, `RateLimiter::mu_`, `RecentItems::mu_`, `FileStore::mu_`, `ThreadPool::mu_`, `Server::connections_mu_` or `Application::maintenance_mu_`, code takes no other lock except `Logger::mu_`. In particular it never takes an org lock or calls into `RecordService` while holding one of these: `BulkService` releases its lock before every record operation, and the webhook worker before every delivery.
4. **`Logger::mu_` is innermost.** Anything may log while holding its own lock; the logger takes no other lock.

Network I/O, password hashing and other slow work happen with no lock
held, or with an org lock held as briefly as possible: every request to
that org waits behind an exclusive lock. Password logins copy the stored
hash under the shared lock, run PBKDF2 unlocked, and take the exclusive
lock only to record the login (rechecking that the password didn't change
meanwhile). API-key lookups search with shared locks. Setting a password
(creating a user, changing or resetting a password) still hashes under the
exclusive lock; those are rare, authenticated operations.

## Transactions (`src/engine/transaction.*`)

Every change to an org's data is atomic: it happens completely or leaves no
trace. Three layers use the same machinery:

- **Write requests.** `authed()` runs each write request in an
  `AtomicScope` on the caller's org. If the handler throws or returns an
  error status, everything the request did is undone -- a record saved
  before its workflow failed, the account and contact of a lead conversion
  whose opportunity failed, an approval marked approved whose outcome
  couldn't be applied -- and none of its webhooks, email or audit entries
  happen. Web forms and the platform admin's org changes do the same
  explicitly.
- **Engine operations.** `RecordService::create`/`update`/`upsert`/`remove`/
  `undelete`/`purge`, lead conversion, merges, ownership transfer and
  approvals each open an `AtomicScope` too, so they are atomic for every
  caller: a bulk job row, the admin CLI's import, the maintenance thread.
  The building blocks (`create_locked`...) put a `SavepointGuard` around
  themselves, so callers that catch a failure and carry on (ownership
  transfer skipping a record it can't move) keep a clean state.
- **Composites.** An `allOrNone` composite is one `OrgTransaction` around
  all of its subrequests; without `allOrNone`, each write subrequest is its
  own transaction.

An `AtomicScope` starts an `OrgTransaction` when the thread has none, and
otherwise marks a **savepoint** in the current one: failing undoes only
what happened since, so a caller can handle the error and continue, while
success leaves the work to the enclosing transaction (which may still roll
it back). Scopes nest freely.

- **Isolation.** The transaction takes the org's exclusive lock for its
  whole life, so no other request sees a partial result. It becomes the
  thread's current transaction; `OrgReadLock`s and `OrgWriteLock`s on its
  org then lock nothing, so ordinary code runs unchanged inside one. The
  cost: a write request holds the exclusive lock for all of its handler,
  including work that used to run under the shared lock (building a new
  record's defaults, writing an attachment body to disk). Reads (GET) are
  unaffected.
- **Undo.** `Database::begin()` starts recording a before-image of every
  record and metadata entry changed, in order. `rollback()` puts them
  back without logging anything; `rollback_to(savepoint)` puts back only
  those after the savepoint, and logs the restoring changes (the undone
  ones are already in the log). If metadata changed, `Org::reload_config()`
  rebuilds just the affected parts of the in-memory configuration -- schema
  (bumping `schema_version` so cached describes are dropped), users,
  profiles, roles, sharing, settings, automation, auto-number counters. A
  failed save usually changed only the counters, so this stays cheap. (A
  full `load_config()` also visits every record to seed the id generator.)
- **In-memory configuration.** Only what was saved can be rolled back: a
  handler must validate its input before changing `org.schema`,
  `org.settings` and the like, never change them and then fail.
- **Durability.** The changes are logged between `txn begin` and
  `txn commit`/`txn abort` markers, written lazily: a transaction that
  changes nothing (a failed validation, a request that only read) leaves
  nothing in the log. Only the commit marker is forced to disk, which also
  covers everything before it, so a write request costs one forced write
  however many records it touches. Replay applies a transaction's entries
  only when it reaches the commit marker, so after a crash an unfinished
  transaction is simply absent. (The abort marker isn't forced: if it is
  lost, replay discards the transaction anyway.) Snapshots can't run
  during a transaction: they need the lock it holds.
- **Effects outside the org.** While a transaction is current,
  `RecordService::hooks()` returns a queue. Saves, deletes, webhooks and
  email are delivered to the real hooks (search index, webhook service,
  outbox) only on commit, still under the lock, and dropped on rollback.
  Other effects use `after_commit()` (audit entries, reset emails, token
  revocations, webhook test deliveries) or `undo_on_rollback()` for things
  that must happen at once (a username claimed in the registry, an
  attachment body written to disk).
- **Limits.** A transaction covers one org; nesting happens through
  savepoints. Bulk jobs are processed in the background after the request,
  so they can't be part of one; an `allOrNone` composite refuses them, and
  each row of a job is a transaction of its own. Record ids, the daily API
  count, assignment-rule rotation and recently viewed items aren't rolled
  back. Failed logins deliberately aren't transactional: the failure count
  must stick.
- **Self-deadlock check.** The org mutex isn't recursive. A thread that
  holds an org through `OrgReadLock`/`OrgWriteLock` outside a transaction
  and tries to lock it again (or start an `AtomicScope` on it) gets a
  `std::logic_error` instead of hanging.

## Metadata (`src/meta`)

`FieldDef` and `ObjectDef` describe fields and objects. `standard_objects.cpp`
defines the built-in objects. `Schema` holds an org's objects, validates
custom definitions, and rebuilds child relationships whenever a lookup is
added or removed.

`codec.cpp` converts between API JSON and stored `FieldValue`s per field
type, enforcing lengths, precision, picklist values and formats.

## Security model (`src/security`, `src/engine/access.*`)

An `AccessChecker` is built for a `Principal` and answers:

* **Object permissions** — may this profile read, create, edit or delete
  this object at all?
* **Field-level security** — may it read or edit this field?
* **Record access** — what access (`None`, `Read`, `Edit`, `All`) does this
  user have to this record?

Record access is the highest of: administrator permissions (*View All*,
*Modify All*, *View All Data*, *Modify All Data*), the org-wide default,
ownership (by the user or anyone below them in the role hierarchy, or by a
queue the user is a member of, or that has a member below them), sharing
rules for the user's role and the roles above it, manual shares, and for
`ControlledByParent` objects the access to the parent record.

Queues (`Org::queues`, metadata `queues`) are owners with `00G` ids. Code
that needs a person for an owner (task owners, the time-based workflow
principal, lead conversion) substitutes the acting user, and notifications
go through `Org::owner_recipients`, which expands a queue to its members.

Multi-factor authentication lives in `auth/totp.*` (RFC 6238 over an
in-tree SHA-1/HMAC-SHA1) and `Authenticator`. Tokens carry a scope: `api`
for sessions, `mfa` for the five-minute step-up token a password login
returns when a code is still needed, `mfa_enroll` for the token that only
the enrollment endpoints accept. `from_token` refuses anything but `api`.
Each accepted TOTP step is remembered per user, so a code can't be
replayed; failed codes feed the same lockout counter as failed passwords,
and a correct password alone doesn't reset it.

The role hierarchy is cached as a parent map; "roles below" is computed by
walking it.

## The save pipeline (`src/engine/record_service.*`)

All writes — REST, composite, bulk, lead conversion, merge, workflow field
updates — go through `RecordService`, under the org's exclusive lock. Each
save is atomic, everything from step 9 on included: if a roll-up or a
workflow action fails, the record, its history, the tasks the workflow
created and the events it queued are all undone.

1. **Resolve** the object and check object permissions.
2. **Apply fields** from the request: field-level security, read-only
   checks, type conversion (`codec`), reference checks (the target exists,
   has the right type, and is visible).
3. **Defaults and auto-numbers** on create.
4. **System fields**: created/modified dates and users, `SystemModstamp`.
5. **Formulas** are recomputed.
6. **Required and unique** fields are checked.
7. **Validation rules** run.
8. **Duplicate check** (Email or Name) when the org enables it.
9. **Store** the record (WAL append and in-memory table update).
10. **Field history** for tracked fields.
11. **Roll-ups** are recalculated on the parent the record points at and,
    if it moved or was detached, on the parent it left; the parent's
    formulas are recomputed with them, and roll-ups of roll-ups follow
    (a few levels up).
12. **Hooks** notify the search index and other listeners.
13. **Workflow rules** run; their field updates re-enter the pipeline.

Deletes check access and delete rules, cascade to master-detail children,
clear or block lookups, and move records to the recycle bin
(`IsDeleted = true`), updating their parents' roll-ups. Undelete reverses
this for the record and the children deleted with it, and recounts their
parents once everything is back. Merges update the master's roll-ups as
they move the duplicates' children. `tropicrm-admin check` recomputes every
roll-up and reports any that differ.

## Time-based workflow (`src/engine/record_service.*`)

A workflow rule's `timeTriggers` are queued in the org metadata entry
`workflowQueue` when the rule fires, inside the save's transaction, so a
rolled-back save queues nothing. Each entry names the rule, the trigger and
the record, and holds its due time: the firing time or the trigger's date
field, plus the offset. Every later save of the record re-evaluates the
rule's criteria for its queued entries: no longer matching drops them, a
changed date field moves them. The maintenance thread first peeks at the
queue under the shared lock; when something is due it takes the queue's
due entries off in one transaction and runs each under its own savepoint as
the record's owner, re-checking the criteria first, so one failing action
is logged and rolled back without stopping the rest.

## Metadata deploys (`src/api/metadata_routes.cpp`)

A package is the org's configuration with every org-specific id replaced
by a name: rules are matched by object and name, users by username,
profiles by name. Diff and deploy run the same walk over the package
(objects, then plain fields, formula fields and roll-ups, sharing
defaults, rules, profiles), so a diff lists exactly what a deploy does.
Rules go through the same checks as the setup endpoints
(`api/tooling_checks.hpp`). A deploy runs in the request's transaction:
every component saves its configuration entry as it goes, and if one
fails, the rollback restores those entries and reloads them, so the org is
untouched. `checkOnly` applies everything inside a savepoint (so each
component is checked against the ones before it) and rolls that back.

## Quote-to-cash (`src/engine/commerce.*`)

Price books, quotes, orders and contracts are standard objects. Their field
rules -- prices from price book entries, totals, order activation, contract
dates and status changes -- run in `apply_standard_behavior()`
(`behaviors.cpp`) like other standard behavior, and `check_standard_delete()`
protects activated orders and contracts and the standard price book.
`commerce.cpp` holds the multi-record processes (quote sync, order from
quote, contract renewal), each one `AtomicScope`, built from the
`RecordService` building blocks so every step gets the usual checks. Orgs
created before these objects existed get the standard price book, profile
permissions and org-wide defaults when they load
(`Org::upgrade_builtin_config()`).

## Formulas (`src/formula`)

`parser.cpp` turns formula text into an AST with precedence climbing.
`evaluator.cpp` walks the AST against a `Context`, which supplies field
values (including lookups through relationships), the prior record, the
running user and the org's time zone. `RecordFormulaContext` in the engine
implements `Context` for records. Parsed formulas are cached by source text.

## Queries (`src/query`)

`parser.cpp` turns TQL into a `Query` AST. `Executor`:

1. resolves every field path against the schema, checking FLS and
   relationship depth, and runs each semi-join subquery once (as the same
   user, through the same filter), keeping the ids it returns in a set
   that `IN`/`NOT IN (SELECT …)` tests rows against;
2. picks a unique or secondary index for an equality filter when it can,
   otherwise scans the table;
3. filters rows with the `WHERE` clause and the caller's record access;
4. sorts, groups and aggregates, applies `HAVING`, `OFFSET` and `LIMIT`;
5. builds result rows, nesting parent fields and running child subqueries.

Results larger than one batch are parked in a `CursorStore` and paged out
through `nextRecordsUrl`.

## Storage (`src/storage`)

Each org has a `Database` under `<data.dir>/orgs/<orgId>/`:

```
orgs/00D5g00000AbCdE/
  snapshot.jsonl   # full image of every table and metadata entry
  wal.log          # changes since the snapshot
  changes.log      # change data capture events kept for readers
  files/           # attachment bodies
```

The write-ahead log is append-only. Each line is

```
<crc32 hex> <length> <json>\n
```

and the JSON is either a record (`put`), a delete marker or a metadata
entry (`schema`, `users`, `sharing`, `settings`, `automation`, …). On
startup the database loads the snapshot and replays the log, verifying
every line's checksum and length. With `data.sync_writes` on (the
default) each append is forced to disk before the write returns, so
acknowledged changes survive power loss. Transactions add `txn`
begin/commit/abort markers, and force the log to disk once, at commit (see
[Transactions](#transactions-srcenginetransaction)). A snapshot writes the whole state
to `snapshot.jsonl.tmp`, forces it to disk, renames it over
`snapshot.jsonl` and only then truncates the log, so a crash at any point
leaves a complete snapshot and log.

A snapshot with an empty log is a no-op (an idle org's shutdown snapshot
writes nothing). Every log entry carries a log sequence number (`lsn`) and a time (`ts`),
and a snapshot's first line records the number it covers. On startup,
entries the snapshot already holds are skipped by number (they remain if
the server stopped between writing a snapshot and truncating the log).

With `data.archive_dir`, a snapshot first copies the log into
`<archive_dir>/<org id>/<n>.wal.log` and afterwards the new snapshot as
`<n+1>.base.jsonl` (the first time, the state the log builds on becomes
base 0), each through a temporary file that is synced and renamed. If
archiving fails the snapshot fails and the log is kept, so nothing reaches
the truncation that the archive lacks. `Database::restore_point_in_time`
loads the newest base taken at or before the target time, then replays the
archived logs from it and the live log in order, skipping entries by
number that it has already seen, applying each transaction at its commit
marker and stopping at the first commit after the target. A transaction is
in the restored state exactly when its commit was logged by then.
`engine::restore_records` writes chosen records of that copy back into the
live org in one transaction, through the usual roll-up and record-event
paths.

`Table` keeps records in memory, keyed by ID, with optional unique and
secondary indexes on individual fields. The whole working set lives in
memory; the log and snapshots make it durable.

With `data.dir` set to an empty string the database is in-memory only, which
is what the tests use.

## Services (`src/services`)

| Service | Notes |
| --- | --- |
| `SearchService` | An inverted index per org, updated by the save hook, with a TF-IDF-style score. Rebuilt at startup. |
| `WebhookService` | A queue with worker threads, HMAC signatures, retries with exponential backoff and a log of recent deliveries. |
| `FileStore` | Attachment bodies on disk under the org's `files/` directory. |
| `ReportService` | Turns report definitions into TQL, runs them as the caller and formats JSON or CSV. |
| `Dashboards` | Runs a dashboard's component reports, optionally as a fixed running user. |
| `BulkService` | Ingest jobs: CSV parsing, background processing on a thread pool, success and failure results. |
| `Outbox` | Outgoing email (password resets, alerts, template sends, subscriptions, case replies), kept for inspection with each message's delivery status. |
| `SmtpRelay` | Delivers the outbox through an SMTP relay on a worker thread: EHLO, optional AUTH PLAIN (loopback only unless allowed), base64 UTF-8 bodies, RFC 2047 subjects, CR/LF stripped from header values; 4xx and network errors retried with doubling delays, 5xx final. |
| `ReportSubscriptions` | Schedules in the org's time zone. Due subscriptions are run outside the org lock, once per recipient *as that recipient*, so an email never holds rows its reader couldn't see; then the next run is recorded. |
| `ChangeEventService` | Change data capture. A record hook (so only committed changes, in commit order) that turns saves, deletes and undeletes of the objects selected in the org metadata entry `changeDataCapture` into events with per-org replay ids. Kept in memory (`cdc.max_events`, `cdc.retention_hours`; the newest event always stays to carry the numbering) and appended unsynced to the org's `changes.log`, which is reloaded at startup and rewritten when it grows to twice the kept events. Readers wait on a condition variable for long polls. |
| `EmailToCase` | A MIME parser (multipart, base64, quoted-printable, RFC 2047, Latin-1, HTML to text) and the intake: gateway token check, de-duplication by Message-ID, threading by HMAC-keyed thread token or `In-Reply-To`/`References`, then the case and `EmailMessage` saved in one transaction. Auto-replies that answer no case are dropped to avoid mail loops. |
| `Templates` | Email templates with `{!Field}` merge fields. |
| `AuditTrail` | Setup changes, kept per org in a bounded ring. |
| `RecentItems` | Each user's recently viewed records. |

## Authentication (`src/auth`, `src/api/authenticator.*`)

Passwords are hashed with PBKDF2-HMAC-SHA256 and a random salt
(`auth.pbkdf2_iterations`). Access tokens are signed with HMAC-SHA256 using
a key stored in `<data.dir>/signing.key`, and carry the org, user and
expiry. Refresh tokens and API keys are random and stored as SHA-256
hashes. Failed logins are counted per user and lead to a temporary lockout.

## Testing (`tests`)

`testing.hpp` is a small test framework: `TEST(suite, name)`, `CHECK`,
`CHECK_EQ`, `CHECK_NEAR`, `CHECK_THROWS_AS`, `CHECK_API_ERROR`, and `REQUIRE`
variants that stop the test. Each suite is a separate CTest entry.

`harness.hpp` provides `TestApp`, which builds an `Application` with
in-memory storage and drives it through `handle()`, and `Fixture`, which
signs up an org and logs in its administrator. Test logins are built at run
time so the sources contain no real addresses.

`test_stress.cpp` (suite `stress`) starts a real server on a local port and
runs many HTTP clients in several orgs at once: admins and standard users
creating, updating, deleting, querying with cursors, searching, upserting,
running composites and bulk jobs, while another thread changes each org's
configuration and runs maintenance. It checks for server errors, for records
leaking between orgs or past sharing, and that every org's data adds up
afterwards. Run it under ThreadSanitizer (`TROPICRM_TSAN=ON`) to check the
locking; `TROPICRM_STRESS_SCALE=N` multiplies the load. Some of its
composites are transactions that roll back, so the final counts also check
that rollbacks leave nothing behind.

`test_transactions.cpp` (suite `transactions`) covers `allOrNone`
composites: what a rollback undoes and what a commit delivers, isolation
from concurrent readers, and crash recovery.

`test_atomic_requests.cpp` (suite `atomic_requests`) covers single requests:
a save whose workflow fails, a lead conversion or approval that fails
half-way, a setup change, web forms, bulk rows and non-`allOrNone`
composite subrequests, plus database savepoints and nested scopes.

## Portability

The code targets C++20 with no compiler extensions. Platform differences are
confined to `http/socket.*` (POSIX sockets vs Winsock). Calendar math uses
Howard Hinnant's civil-date algorithms rather than the C library, so it
doesn't depend on the server's time zone. Builds are warning-clean with GCC
and Clang at `-Wall -Wextra -Wpedantic` and with MSVC at `/W4`. MSVC builds
use the standards-conforming preprocessor (`/Zc:preprocessor`, set in
`CMakeLists.txt`); the tests pass raw string literals and
braced initializers as macro arguments, which the legacy preprocessor doesn't
handle reliably.
