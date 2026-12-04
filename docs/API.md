# TropiCRM REST API

All endpoints accept and return JSON (`Content-Type: application/json`) unless
noted. Data endpoints live under `/services/data/v1`; the examples below
abbreviate that prefix to `…/`.

* [Conventions](#conventions)
* [Authentication](#authentication)
* [Discovery and limits](#discovery-and-limits)
* [Records](#records)
* [Query and search](#query-and-search)
* [Composite requests](#composite-requests)
* [Users and API keys](#users-and-api-keys)
* [Setup (Tooling API)](#setup-tooling-api)
* [Queues](#queues)
* [Sharing](#sharing)
* [Actions](#actions)
* [Approvals](#approvals)
* [Email templates](#email-templates)
* [Reports, dashboards and forecasts](#reports-dashboards-and-forecasts)
* [Quote-to-cash](#quote-to-cash)
* [Bulk ingest](#bulk-ingest)
* [Webhooks](#webhooks)
* [Files](#files)
* [Web-to-Lead and Web-to-Case](#web-to-lead-and-web-to-case)
* [Email-to-Case](#email-to-case)
* [Metadata deploys](#metadata-deploys)
* [Change data capture](#change-data-capture)
* [Audit, recent items and health](#audit-recent-items-and-health)
* [Platform administration](#platform-administration)

---

## Conventions

### IDs

Record IDs follow the Salesforce format: a three-character key prefix that
names the object (`001` Account, `003` Contact, `00Q` Lead, `006` Opportunity,
`500` Case, …), followed by twelve base-62 characters. Every API that takes an
ID accepts the case-sensitive 15-character form and the case-insensitive
18-character form; responses always use 18 characters.

### Field names

Field names are case-insensitive on input and returned with their canonical
spelling. Custom objects and custom fields end in `__c`. Relationship fields
end in `Id` for standard lookups and `__c` for custom ones; the relationship
itself is named without the `Id` suffix (`Account`) or with `__r`
(`Project__r`).

### Values

| Field type | JSON representation |
| --- | --- |
| text, email, phone, URL, picklist | string |
| multi-select picklist | string of values separated by `;`, or an array of strings on input |
| number, currency, percent | number |
| checkbox | `true` / `false` |
| date | `"YYYY-MM-DD"` |
| date/time | `"YYYY-MM-DDThh:mm:ss.sssZ"` (UTC); offsets are accepted on input |
| lookup / master-detail | record ID string |

`null` clears a field. Read-only fields (system fields, formulas, roll-ups,
auto-numbers) are rejected on create and update.

### Errors

Errors use HTTP status codes and a JSON array body:

```json
[
  {
    "errorCode": "REQUIRED_FIELD_MISSING",
    "message": "Required fields are missing: [LastName]",
    "fields": ["LastName"]
  }
]
```

| Status | Typical codes |
| --- | --- |
| 400 | `INVALID_FIELD`, `REQUIRED_FIELD_MISSING`, `FIELD_CUSTOM_VALIDATION_EXCEPTION`, `MALFORMED_QUERY`, `INVALID_QUERY_LOCATOR`, `DUPLICATE_VALUE`, `ENTITY_IS_LOCKED`, `STORAGE_LIMIT_EXCEEDED` (new records once the org's `storageMb` is used up), OAuth errors (`invalid_grant`, …) |
| 401 | `INVALID_SESSION_ID` |
| 403 | `INSUFFICIENT_ACCESS`, `INSUFFICIENT_ACCESS_OR_READONLY`, `API_DISABLED_FOR_ORG`, `WEB_FORMS_DISABLED` |
| 404 | `NOT_FOUND`, `ENTITY_IS_DELETED` |
| 405 | `METHOD_NOT_ALLOWED` |
| 409 | conflicts such as a duplicate username |
| 412 | `PRECONDITION_FAILED` |
| 413 | request body larger than `server.max_body_bytes` |
| 429 | `REQUEST_LIMIT_EXCEEDED` — the org's daily allowance, or the per-address limit on public endpoints (with `Retry-After`) |
| 500 | `UNKNOWN_EXCEPTION` |

### Writes are atomic

Every request that changes data (POST, PATCH, PUT, DELETE) either happens
completely or not at all. When it fails -- with any error status -- nothing
it did remains: not the record saved before its workflow rule failed, not
the account created before a lead conversion failed at the opportunity, not
an approval marked approved whose outcome couldn't be applied, not part of a
setup change. Webhooks, email (workflow alerts, template sends, reset
codes), search indexing and setup audit entries for a request happen only
once it has succeeded. While a write request runs, other requests to the
same org wait for it; reads never see half of it.

The same holds for each web form submission, each row of a bulk job and
each subrequest of a composite (see [Composite requests](#composite-requests)).
Some things aren't undone: the daily API count, record ids, recently viewed
items, and failed login attempts (which count towards a lockout).

### Usage header

Every authenticated response carries
`Sforce-Limit-Info: api-usage=<used>/<limit>` for the org's daily API
allowance.

### CORS

Cross-origin requests are allowed from the origins listed in
`cors.allowed_origins` (comma-separated); those origins may send the `sid`
session cookie. An entry of `*` lets any origin call the API with a bearer
token or API key, but never with the cookie. The list is empty by default,
which allows no cross-origin access. Preflight requests are answered without
authentication.

---

## Authentication

Authenticated endpoints take one of:

* `Authorization: Bearer <access_token>` — from the token endpoint.
* `Authorization: ApiKey <key>` — a long-lived key created by a user (see
  [API keys](#users-and-api-keys)).

### `POST /services/signup`

Creates an org and its first user, who gets the System Administrator profile.

```json
{
  "company": "Acme Corp",
  "username": "<login>",
  "firstName": "Ada",
  "lastName": "Admin",
  "password": "<password>"
}
```

`email` is optional and defaults to the username.

Response `201`:

```json
{"orgId": "00D…", "username": "<login>", "loginUrl": "/services/oauth2/token"}
```

Passwords must be at least eight characters and contain a letter and a digit.
Usernames are unique across the whole server.

### `POST /services/oauth2/token`

Form-encoded (`application/x-www-form-urlencoded`).

| Grant | Parameters |
| --- | --- |
| `password` | `username`, `password`, and `mfa_code` for users with multi-factor authentication (optional: see below) |
| `mfa` | `mfa_token`, `mfa_code` |
| `refresh_token` | `refresh_token` |

Response `200`:

```json
{
  "access_token": "…",
  "refresh_token": "…",
  "token_type": "Bearer",
  "instance_url": "",
  "id": "/services/oauth2/userinfo",
  "org_id": "00D…",
  "user_id": "005…",
  "issued_at": "1763300000000",
  "expires_in": 7200
}
```

After `auth.max_failed_logins` bad passwords in a row the user is locked out
for `auth.lockout_minutes`. Inactive users and users of suspended orgs cannot
log in. Changing or resetting a user's password ends their existing
sessions: access tokens issued before the change stop working and refresh
tokens are revoked.

### Multi-factor authentication

Users can protect their logins with an authenticator app (TOTP, RFC 6238:
6 digits, 30-second steps, SHA-1, as Google Authenticator, Microsoft
Authenticator, 1Password and the like compute them). An org can require
it for everyone with the setting `requireMfa`.

A password login of a user with MFA on answers `401`
`{"error": "mfa_required", "mfa_token": "…"}` unless it carried a valid
`mfa_code`. Exchange the `mfa_token` (valid five minutes, once) with
`grant_type=mfa&mfa_token=…&mfa_code=123456` for the usual tokens. A code
is accepted once (a replayed code fails) and one step either side of the
current one, for clock drift. Wrong codes count towards the account
lockout like wrong passwords. A recovery code works in place of a code,
once.

When the org requires MFA and the user hasn't set it up, the password
login answers `401 {"error": "mfa_enrollment_required", "enrollment_token":
"…"}`. That token (valid 15 minutes) works only for the enrollment
endpoints below; verifying completes the login and returns the tokens.
API keys are machine credentials and never ask for a code; step-up and
enrollment tokens work nowhere else.

| Request | Effect |
| --- | --- |
| `GET /services/auth/mfa` | `mfaEnabled`, `enrollmentPending`, `recoveryCodesLeft`, `requiredByOrg`. |
| `POST /services/auth/mfa/enroll` | Starts enrollment: `{"secret", "otpauthUrl"}` (show the URL as a QR code). With a session or an enrollment token. |
| `POST /services/auth/mfa/verify` | `{"code": "123456"}` from the app: turns MFA on and returns ten `recoveryCodes`, shown once. With an enrollment token, also the access and refresh tokens. |
| `POST /services/auth/mfa/recoveryCodes` | `{"code"}`: ten new recovery codes; the old ones stop working. |
| `POST /services/auth/mfa/disable` | `{"code"}`: turns MFA off (not while the org requires it). |
| `POST …/users/{id}/mfa/reset` | Manage Users: clears a user's MFA (a lost phone) and ends their sessions. |

The secret and recovery codes are never returned by the users API (only
`mfaEnabled`); recovery codes are stored as hashes.

### `POST /services/oauth2/revoke`

Form parameter `token`: revokes an access or refresh token. Always returns
`200`.

### `GET /services/oauth2/userinfo`

Returns the caller's user ID, org ID, name, profile, role, locale and time
zone.

### `POST /services/auth/password/forgot`

`{"username": "<login>"}`. Queues a reset code to the user's email address
through the outbox. Always returns `200` with the same message, whether or
not the user exists.

### `POST /services/auth/password/reset`

`{"username": "<login>", "code": "<code>", "newPassword": "<password>"}`.
Codes expire after `auth.password_reset_ttl_minutes` and can be used once.
Returns `200` with `{"success": true}`.

---

## Discovery and limits

### `GET /services/data`

Lists the available API versions. No authentication.

### `GET …/`

Lists the top-level resources for v1.

### `GET …/limits`

The org's daily API allowance and usage, storage use, and data limits.

### `GET …/sobjects`

Every object the caller can see, with its label, key prefix and CRUD
permissions.

### `GET …/sobjects/{object}/describe`

Full metadata for one object: fields (type, length, precision, picklist
values, reference targets, required/unique/externalId flags, and
`createable`/`updateable`/`calculated` from the caller's point of view), child
relationships and record URLs. Fields the caller's profile hides are omitted.

### `GET …/sobjects/{object}`

Object summary plus the caller's most recently viewed records of that type.

---

## Records

### Create — `POST …/sobjects/{object}`

```json
{"Name": "Globex", "Industry": "Manufacturing", "AnnualRevenue": 2500000}
```

Response `201` with a `Location` header:

```json
{"id": "001…", "success": true, "errors": []}
```

`OwnerId` defaults to the caller. Defaults, auto-numbers, formulas and
roll-ups are filled in by the server. A lookup or master-detail value must
point at a record the caller can read; otherwise the save fails with
`INSUFFICIENT_ACCESS_ON_CROSS_REFERENCE_ENTITY`.

Optional headers:

| Header | Effect |
| --- | --- |
| `Sforce-Auto-Assign: true` | Runs active assignment rules on Leads and Cases. |
| `Sforce-Duplicate-Rule-Header: allowSave=true` | Saves even when the duplicate check finds a match (needs the org's `duplicateRules` setting). |

### Read — `GET …/sobjects/{object}/{id}`

Returns every readable field, or only those in `?fields=Name,Industry`. The
response carries an `ETag`; send it back in `If-None-Match` to get `304 Not
Modified` when nothing changed.

### Update — `PATCH …/sobjects/{object}/{id}`

Sends only the fields to change. Returns `204`. With `If-Match: "<etag>"` the
update fails with `412` if someone else changed the record first.

Records in an approval process are locked: only administrators and the
current approver can edit them.

### Delete — `DELETE …/sobjects/{object}/{id}`

Moves the record to the recycle bin and returns `204`. Child records follow
the relationship's delete rule: master-detail children are deleted with the
parent, lookups are cleared, and restricted lookups block the delete.

### Upsert — `PATCH …/sobjects/{object}/{externalIdField}/{value}`

Updates the record whose external ID field equals `value`, or creates one.
Returns `200` for an update and `201` for an insert. The field must be marked
`externalId` and is matched case-insensitively.

### History — `GET …/sobjects/{object}/{id}/history`

Field-level changes to the record, newest first:

```json
{
  "totalSize": 1,
  "done": true,
  "records": [
    {"Id": "017…", "ParentId": "006…", "Field": "StageName", "OldValue": "Prospecting",
     "NewValue": "Closed Won", "CreatedById": "005…", "CreatedDate": "2026-11-02T15:04:05.000Z"}
  ]
}
```

### Activities — `GET …/sobjects/{object}/{id}/activities`

Tasks and Events related to the record through `WhatId` or `WhoId`, newest
first.

### Recycle bin

| Request | Effect |
| --- | --- |
| `GET …/recyclebin` | Deleted records the caller can see. |
| `POST …/recyclebin/{id}/undelete` | Restores a record and the children deleted with it. |
| `DELETE …/recyclebin/{id}` | Purges the record permanently. |

Deleted records are purged automatically after the org's `recycleBinDays`.

---

## Query and search

### `GET …/query?q=<TQL>`

Runs a TQL query (see [QUERY.md](QUERY.md)) with the caller's sharing and
field-level security applied.

```json
{
  "totalSize": 3120,
  "done": false,
  "nextRecordsUrl": "/services/data/v1/query/01g…",
  "records": [
    {"attributes": {"type": "Contact", "url": "/services/data/v1/sobjects/Contact/003…"},
     "Id": "003…", "Name": "Hank Scorpio", "Account": {"Name": "Globex"}}
  ]
}
```

Results come back in batches of 2,000 records by default. Set
`Sforce-Query-Options: batchSize=500` to change this (200–2,000). Fetch the
next batch from `nextRecordsUrl`. Cursors expire after fifteen minutes of
inactivity.

### `GET …/queryAll?q=<TQL>`

Like `query`, but includes records in the recycle bin (`IsDeleted = true`).

### `GET …/query/{cursor}`

The next batch of an earlier query.

### `GET …/search?q=<text>&objects=Account,Contact&limit=25`

Full-text search across searchable fields. Every term must appear in a
record for it to match; the last term also matches as a prefix, so partial
input works for type-ahead. Results are ranked by a TF-IDF style score that
favours exact and rare terms in short records. `limit` is 1–200 (default 25).
Only fields the caller can read count towards a match, so search can't be
used to test the value of a field hidden by field-level security.

```json
{
  "searchRecords": [
    {"attributes": {"type": "Account", "url": "…"}, "Id": "001…", "Name": "Globex", "score": 2.31}
  ]
}
```

---

## Composite requests

### `POST …/composite`

Runs up to 25 subrequests in order. Later subrequests can refer to the
results of earlier ones with `@{referenceId.field}`. Subrequests can't be
composite requests themselves. In a body, references are replaced inside
string values only, and the referenced text stays text: a quote in it can't
change the shape of the JSON.

```json
{
  "allOrNone": true,
  "compositeRequest": [
    {"method": "POST", "url": "/services/data/v1/sobjects/Account",
     "referenceId": "acct", "body": {"Name": "Initech"}},
    {"method": "POST", "url": "/services/data/v1/sobjects/Contact",
     "referenceId": "boss", "body": {"LastName": "Lumbergh", "AccountId": "@{acct.id}"}}
  ]
}
```

Response:

```json
{
  "compositeResponse": [
    {"referenceId": "acct", "httpStatusCode": 201, "httpHeaders": {}, "body": {"id": "001…", "success": true, "errors": []}},
    {"referenceId": "boss", "httpStatusCode": 201, "httpHeaders": {}, "body": {"id": "003…", "success": true, "errors": []}}
  ]
}
```

With `allOrNone: true` the subrequests form one transaction:

* **All or nothing.** If any subrequest fails, processing stops and
  everything the earlier ones did is undone: records created, updated or
  deleted (including what workflow rules, roll-ups and field history did
  because of them), auto-numbers, and configuration such as fields, users,
  profiles, settings and webhooks. Every subrequest is then reported as
  failed: the one that failed with its error, the others with
  `PROCESSING_HALTED`.
* **Effects only on success.** Webhooks, email (workflow alerts, template
  sends, password-reset codes), search indexing and setup audit entries
  happen only once the whole request has succeeded.
* **Isolated.** Other requests to the org wait until the transaction
  finishes, so they never see part of it. Later subrequests do see what
  earlier ones did.
* **Durable.** A crash before the transaction finishes loses all of it.
* Bulk job endpoints can't be used in an `allOrNone` composite (jobs run
  in the background after the request).

Without `allOrNone`, each subrequest stands on its own: later ones still run
after a failure. Each is atomic by itself (see [Writes are
atomic](#writes-are-atomic)): a failed subrequest leaves nothing behind,
and the others keep their results.

---

## Users and API keys

Users are managed by anyone whose profile has *Manage Users*.

| Request | Effect |
| --- | --- |
| `GET …/users` | Lists users in the org. |
| `GET …/users/{id}` | One user. |
| `POST …/users` | Creates a user (`username`, `firstName`, `lastName`, `email`, `profileName` or `profileId`, `roleId`, `managerId`, `password`, `timezone`, `locale`, `title`, `department`). Without a password the user is sent a reset code. |
| `PATCH …/users/{id}` | Updates a user. Set `"active": false` to deactivate. |
| `POST …/users/{id}/password` | `{"newPassword": …}`. Users changing their own password also send `currentPassword`. |

Users can also be read through TQL: `SELECT Name, Title FROM User`.

API keys belong to the user who creates them and carry that user's access:

| Request | Effect |
| --- | --- |
| `GET …/users/me/apikeys` | Lists the caller's keys (ID, prefix and label only). |
| `POST …/users/me/apikeys` | `{"label": "ci"}`; returns the key once. |
| `DELETE …/users/me/apikeys/{keyId}` | Revokes a key. |

---

## Setup (Tooling API)

Setup endpoints need the *Customize Application* permission unless noted.

### Custom objects and fields

| Request | Effect |
| --- | --- |
| `GET …/tooling/objects` | Lists objects with their custom field counts. |
| `POST …/tooling/objects` | Creates a custom object: `{"name": "Project__c", "label": "Project", "pluralLabel": "Projects"}`. |
| `POST …/tooling/objects/{object}/fields` | Adds a custom field (see below). |
| `PATCH …/tooling/objects/{object}/fields/{field}` | Changes a field's label, help text, picklist values, length, required, unique or externalId flags, or formula. |
| `DELETE …/tooling/objects/{object}/fields/{field}` | Deletes a custom field and its data. |

Field definitions:

```json
{"name": "Budget__c", "type": "currency", "precision": 16, "scale": 2, "required": false}
{"name": "Stage__c", "type": "picklist", "picklistValues": ["Plan", "Build", "Run"], "restrictedPicklist": true}
{"name": "Account__c", "type": "lookup", "referenceTo": "Account", "relationshipName": "Account", "deleteRule": "SetNull"}
{"name": "Project__c", "type": "masterdetail", "referenceTo": "Project__c"}
{"name": "Ref__c", "type": "autonumber", "displayFormat": "PRJ-{0000}"}
{"name": "Margin__c", "type": "formula", "returnType": "percent", "formula": "(Amount - Cost__c) / Amount"}
{"name": "Total__c", "type": "summary", "summaryOperation": "sum",
 "summarizedObject": "Task__c", "summaryForeignKey": "Project__c", "summarizedField": "Hours__c"}
```

`type` is one of `string`, `textarea`, `email`, `phone`, `url`, `double`,
`currency`, `percent`, `boolean`, `date`, `datetime`, `picklist`,
`multipicklist`, `lookup`, `masterdetail`, `autonumber`, `formula` or
`summary`. Roll-up operations are `count`, `sum`, `min` and `max`, with an
optional `summaryFilter` formula.

### Rules

Each rule type has `GET` (list), `POST` (create) and `DELETE …/{id}`:

| Path | Rule |
| --- | --- |
| `…/tooling/validationRules` | `object`, `name`, `errorConditionFormula`, `errorMessage`, `errorDisplayField`, `active` |
| `…/tooling/workflowRules` | `object`, `name`, `criteria`, `onCreate`, `onUpdate`, `onlyWhenNewlyTrue`, `actions`, `timeTriggers`, `active` |
| `…/tooling/assignmentRules` | `object` (`Lead` or `Case`), `name`, `criteria`, `userIds`, `sortOrder`, `active` |
| `…/tooling/approvalProcesses` | `object`, `name`, `entryCriteria`, `steps`, `approvedField`/`approvedValue`, `rejectedField`/`rejectedValue`, `active` |

A validation rule blocks a save when its formula evaluates to `true`.
Workflow actions:

```json
{"type": "FieldUpdate", "field": "Priority", "value": "\"High\""}
{"type": "CreateTask", "subject": "Follow up", "dueInDays": 3}
{"type": "Webhook", "webhookId": "0Wh…"}
{"type": "EmailAlert", "recipient": "owner", "subject": "Big deal closed"}
```

A workflow rule can also run actions later, with `timeTriggers`:

```json
{
  "name": "Chase stalled deals",
  "object": "Opportunity",
  "criteria": "AND(Amount > 50000, NOT(IsClosed))",
  "onUpdate": true,
  "onlyWhenNewlyTrue": true,
  "actions": [],
  "timeTriggers": [
    {"offsetDays": 3, "actions": [{"type": "CreateTask", "subject": "Check in"}]},
    {"offsetDays": -7, "dateField": "CloseDate",
     "actions": [{"type": "EmailAlert", "recipient": "owner", "subject": "Closes in a week"}]}
  ]
}
```

A trigger runs `offsetDays` and `offsetHours` after the rule fired, or, with
`dateField` (a date or date/time field), relative to that field: a negative
offset runs before it. Waiting actions are kept with the org's data, so
they survive restarts and are part of the transaction that queued them.
They follow changes to their date field, are dropped when the record stops
meeting the criteria (or the date field is cleared, or the rule is deleted),
and re-check the criteria just before running. They run as the record's
owner, on the server's minute timer; an action that fails is logged and
doesn't stop the others. Rules with time triggers must run on create only
or with `onlyWhenNewlyTrue`, or every edit would queue them again (at most
10 triggers, offsets within ten years).

| Request | Effect |
| --- | --- |
| `GET …/tooling/workflowQueue` | Actions waiting to run: `ruleId`, `trigger`, `recordId`, `dueAt`. Needs View Setup. |
| `DELETE …/tooling/workflowQueue/{id}` | Cancels one. Needs Customize Application. |

Assignment rules are evaluated in `sortOrder`; the first match assigns the
record round-robin across its `userIds`.

### Profiles and roles

| Request | Effect |
| --- | --- |
| `GET …/tooling/profiles` | Profiles with their object and field permissions. |
| `POST …/tooling/profiles` | Clones a profile: `{"name": …, "cloneFrom": "Standard User"}` (by name). Needs *Manage Users*. |
| `PATCH …/tooling/profiles/{id}` | Changes object permissions (`read`, `create`, `edit`, `delete`, `viewAll`, `modifyAll`), field permissions (`readable`, `editable`) and system permissions. Needs *Manage Users*: profiles grant permissions, so *Customize Application* alone isn't enough. The standard profiles can't be renamed. |
| `GET …/tooling/roles` | The role hierarchy. |
| `POST …/tooling/roles` | `{"name": "VP Sales", "parentRoleId": "00E…"}` |
| `PATCH …/tooling/roles/{id}` | Renames or re-parents a role. Cycles are rejected. |
| `DELETE …/tooling/roles/{id}` | Deletes a role with no users and no child roles. |

The standard profiles are System Administrator, Standard User, Read Only,
Marketing User and Integration User.

### Org settings

`GET`/`PATCH …/tooling/settings`:

```json
{
  "timezone": "America/New_York",
  "currency": "USD",
  "locale": "en_US",
  "currencyRates": {"EUR": 0.92},
  "apiCallsPerDay": 15000,
  "maxQueryRows": 50000,
  "recycleBinDays": 15,
  "duplicateRules": true,
  "webForms": false,
  "webFormReturnHosts": ["www.example.com", "*.example.org"],
  "businessHours": {"startMinute": 540, "endMinute": 1020, "workdays": 62,
                    "slaHours": {"High": 4, "Medium": 24, "Low": 72}}
}
```

`currencyRates` must be between 1e-9 and 1e9. Business hours must be a
non-empty span within one day with at least one working day (`workdays` is a
bit per weekday, Sunday = 1). `webFormReturnHosts` lists where web forms may
redirect (see [Web-to-Lead](#web-to-lead-and-web-to-case)).

---

## Queues

A queue holds records until one of its members takes them: support
cases, inbound leads. Set `OwnerId` to a queue's id (`00G…`) like a user's.
Members get owner access to the queue's records; users above a member in
the role hierarchy get edit access, as for the member's own records.

| Request | Effect |
| --- | --- |
| `GET …/tooling/queues` | Queues, with `recordCount`. |
| `POST …/tooling/queues` | `{"name", "objects": ["Case", "Lead"], "memberIds": ["005…"], "notifyMembers": true}`. Leads, Cases, Orders and custom objects can be queued. Manage Users or Customize Application. |
| `PATCH …/tooling/queues/{id}` | Changes any of those (an object the queue still owns records of can't be removed). |
| `DELETE …/tooling/queues/{id}` | Refused while it owns records (recycle bin included) or an assignment rule assigns to it. |
| `POST …/actions/queues/{id}/accept` | `{"recordIds": ["500…"]}`: a member takes records; they become the owner. All or none: a record someone else took first fails the request with `NOT_IN_QUEUE`. |

With `notifyMembers`, members are emailed when a record arrives in the
queue (created there, assigned there, or moved there). Assignment rules
can list queue ids among their `userIds`. Workflow email alerts to the
owner of a queued record go to the queue's members; a task "for the owner"
goes to the user who saved the record, since queues can't own tasks.
Converting a queued lead gives the new records to the converting user.

---

## Sharing

`GET`/`PUT …/tooling/sharing` reads or replaces the org's sharing model:

```json
{
  "organizationWideDefaults": {"Account": "Private", "Opportunity": "Private", "Case": "PublicRead"},
  "sharingRules": [
    {"name": "West accounts", "object": "Account", "field": "BillingState",
     "value": "CA", "roleId": "00E…", "access": "Edit"}
  ]
}
```

Org-wide defaults are `Private`, `PublicRead`, `PublicReadWrite` or
`ControlledByParent`. Access levels are `Read`, `Edit` and `All`.

A user can see a record when any of these hold:

1. The profile has *View All* for the object, or *View All Data*.
2. The org-wide default is `PublicRead` or `PublicReadWrite`.
3. The user owns the record, or someone below them in the role hierarchy does.
4. A sharing rule grants the user's role access.
5. A manual share grants the user access.
6. For `ControlledByParent` objects, the user can see the parent.

### Manual shares — `POST …/sobjects/{object}/{id}/shares`

`{"userId": "005…", "access": "Read", "reason": "Covering for Pat"}`. Only the
owner, someone above the owner in the hierarchy or an administrator can
share a record.

---

## Actions

### Convert a lead — `POST …/actions/convertLead`

```json
{
  "leadId": "00Q…",
  "convertedStatus": "Closed - Converted",
  "accountId": "001…",
  "contactId": "003…",
  "doNotCreateOpportunity": false,
  "opportunityName": "Initech - Platform",
  "ownerId": "005…"
}
```

`accountId` and `contactId` are optional. Without `accountId`, the lead is
attached to an existing account whose name matches its company, if the
caller can read one; otherwise the company becomes a new account. Without
`contactId`, the lead's name becomes a new contact. Returns the IDs of the account,
contact and opportunity. A converted lead can't be edited or converted again.

### Merge — `POST …/actions/merge`

`{"object": "Account", "masterId": "001…", "duplicateIds": ["001…"], "fields": {"Phone": "555-0100"}}`.
Merges one or two duplicates into the master. `fields` holds values to write
to the master first, typically the ones chosen from the duplicates. Related
records are re-parented to the master and the duplicates are deleted, so the
caller needs edit access to the master and delete access to each duplicate.
Returns the master ID, the merged IDs and how many related records moved.

### Transfer ownership — `POST …/actions/transferOwnership`

`{"object": "Account", "fromUserId": "005…", "toUserId": "005…"}`. Moves every
record of that type owned by one user to another; needs *Modify All Data*.
Returns the number transferred and the IDs that failed.

---

## Approvals

Define approval processes in the Tooling API. Each step names an `approver`:
a user ID, or `manager` for the submitter's manager.

| Request | Effect |
| --- | --- |
| `POST …/process/approvals` | `{"recordId": "006…", "comments": "Please review"}` submits a record. |
| `GET …/process/approvals` | Requests waiting on the caller. `?view=submitted` lists the caller's own submissions. |
| `POST …/process/approvals/{id}` | `{"action": "Approve" \| "Reject" \| "Recall", "comments": "…"}` |

A record is locked from the moment it is submitted until the request is
approved, rejected or recalled. On final approval or rejection the process's
field update is applied.

---

## Email templates

| Request | Effect |
| --- | --- |
| `GET …/emailTemplates` | Templates visible to the caller. |
| `POST …/emailTemplates` | `{"name": …, "object": "Contact", "subject": …, "body": …, "public": true}` |
| `DELETE …/emailTemplates/{id}` | Deletes a template. |
| `POST …/emailTemplates/{id}/render` | `{"recordId": "003…"}` returns the merged subject and body. |
| `POST …/emailTemplates/{id}/send` | Renders and queues the message in the outbox. |

Merge fields look like `{!FirstName}` or `{!Account.Name}`, with an optional
fallback: `{!Title, "there"}`. Fields are filled in with the access of the
user rendering the template: a field they can't read, or one reached
through a record they can't see, renders as blank (or the fallback).

### `GET …/outbox`

Messages queued for delivery (password resets, email alerts, template sends,
report subscriptions, case replies). Administrators only. Password-reset
messages are listed with `"confidential": true` and their body withheld:
the code in them would let whoever reads it take over the recipient's
account.

With an SMTP relay configured (`email.smtp_host` and `email.from_address`)
each message is delivered by a background worker and its `status` moves
from `queued` to `sent`, or to `failed` with `lastError` after a permanent
refusal (5xx) or `email.max_attempts` temporary failures, retried with
doubling delays. Without a relay, messages are `logged` only. Mail is sent
as base64 UTF-8 text with RFC 2047 subjects; header values never carry line
breaks from the data.

---

## Reports, dashboards and forecasts

### Reports

| Request | Effect |
| --- | --- |
| `GET …/analytics/reports` | Reports the caller can see. |
| `POST …/analytics/reports` | Creates a report (below). |
| `GET …/analytics/reports/{id}` | One report definition. |
| `DELETE …/analytics/reports/{id}` | Deletes a report. |
| `POST …/analytics/reports/{id}/run` | Runs the report. `?format=csv` returns CSV. |

```json
{
  "name": "Pipeline by stage",
  "object": "Opportunity",
  "columns": ["Name", "Amount", "CloseDate"],
  "groupings": ["StageName"],
  "aggregate": "SUM(Amount)",
  "filter": "IsClosed = false",
  "sortBy": "Amount",
  "sortDescending": true,
  "rowLimit": 2000,
  "public": true
}
```

A report with `groupings` is a summary report; without, it's tabular.
A summary report's `grandTotal` is its aggregate over every matching record
(the average of all records for `AVG`, not a sum of group values).
Reports always run as the caller, so two users can get different numbers
from the same report.

### Report subscriptions

| Request | Effect |
| --- | --- |
| `GET …/analytics/reports/{id}/subscriptions` | Subscriptions you own or receive (all of them with Manage Users). |
| `POST …/analytics/reports/{id}/subscriptions` | Subscribes (below). Needs Export Reports. |
| `DELETE …/analytics/reports/{id}/subscriptions/{subId}` | Unsubscribes. The owner, or Manage Users. |

```json
{"frequency": "weekly", "weekday": 1, "hour": 7, "recipients": ["005…", "005…"]}
```

`frequency` is `daily`, `weekly` (`weekday` 0 = Sunday … 6) or `monthly`
(`dayOfMonth` 1–28), at `hour` in the org's time zone. `recipients`
defaults to you; adding anyone else needs Manage Users and a public report.
Each recipient gets the report **as it runs for them**, so nobody receives
rows they couldn't see by running it themselves; recipients without Export
Reports get the row count and totals but not the rows. The email carries up
to 200 rows as CSV. Deleting a report deletes its subscriptions.

### Dashboards

| Request | Effect |
| --- | --- |
| `GET …/analytics/dashboards` | Lists dashboards. |
| `POST …/analytics/dashboards` | `{"name": …, "runningUserId": "005…", "components": [{"title": …, "reportId": …, "display": "bar"}]}` |
| `GET …/analytics/dashboards/{id}` | One dashboard. |
| `DELETE …/analytics/dashboards/{id}` | Deletes a dashboard. |
| `POST …/analytics/dashboards/{id}/run` | Runs every component's report and returns the results. |

With `runningUserId`, every viewer sees the data as that user sees it. Only
users with *View All Data* can set a running user other than themselves, and
a dashboard runs as its running user only while its owner still has that
permission; otherwise it runs as the viewer.

### Forecasts — `GET …/forecasts?start=2026-10-01&end=2026-12-31`

Sums open and closed opportunity amounts by forecast category (`Pipeline`,
`Best Case`, `Commit`, `Closed`) for the caller and everyone below them in
the role hierarchy, broken down by owner.

## Quote-to-cash

Price books, quotes, orders and contracts are standard objects, used through
the ordinary record, query and bulk endpoints. Their rules and the actions
below take a deal from quote to order to contract.

| Object | Purpose | Sharing |
| --- | --- | --- |
| `Pricebook2` | A price list. Every org has one `IsStandard` price book, created for it, which can't be deleted. | Public read |
| `PricebookEntry` | A product's price in one price book and currency (`Pricebook2Id`, `Product2Id`, `UnitPrice`, `CurrencyIsoCode`, `IsActive`). | Follows the price book |
| `Quote` | A priced proposal on an opportunity (`OpportunityId`, master-detail). `QuoteNumber` is automatic; `AccountId` follows the opportunity; `Pricebook2Id` defaults to the opportunity's, else the standard one. | Follows the opportunity |
| `QuoteLineItem` | A quote line (`QuoteId`, `PricebookEntryId` or `Product2Id`, `Quantity`, `UnitPrice`, `Discount`, `SubscriptionTermMonths`, `BillingFrequency`). | Follows the quote |
| `Order` | A Draft or Activated order for an account (`AccountId`, `EffectiveDate`, optional `QuoteId`, `ContractId`). `OrderNumber` is automatic. | Follows the account |
| `OrderItem` | An order product (`OrderId`, `PricebookEntryId` or `Product2Id`, `Quantity`, `UnitPrice`, `ServiceDate`, `EndDate`). | Follows the order |
| `Contract` | An agreement with an account (`AccountId`, `StartDate`, `ContractTerm` in months, `OwnerExpirationNotice`, `AutoRenew`). `ContractNumber` is automatic. | Follows the account |

Standard users read price books and entries; administrators maintain them.
Opportunities have `Pricebook2Id` and a read-only `SyncedQuoteId`, and
opportunity products accept a `PricebookEntryId` too.

**Pricing rules**

- A product has one price per price book and currency (`DUPLICATE_VALUE`).
  It needs a standard price before it can be added to another price book,
  and a product with prices can't be deleted.
- A line given a `PricebookEntryId` takes the entry's product and list price
  (`ListPrice`), and its sales price too unless `UnitPrice` is sent. The entry
  must be active, from the parent's price book and in the parent's currency
  (`FIELD_INTEGRITY_EXCEPTION`).
- A quote's price book can't change while it has lines.

**Quote totals.** A line's `Subtotal` is `Quantity × UnitPrice`, times
`SubscriptionTermMonths` for a subscription line (whose `UnitPrice` is per
month); `TotalPrice` applies the line's `Discount` percentage, and
`MonthlyRecurringRevenue` is the discounted monthly amount of subscription
lines. The quote adds them up (`Subtotal`, `TotalPrice`,
`MonthlyRecurringRevenue`, `LineItemCount`), with `Discount` = `Subtotal` −
`TotalPrice` and `GrandTotal` = `TotalPrice` + `Tax` + `ShippingHandling`.

**Order and contract lifecycle**

- An order is created as Draft and can be activated once it has products.
  Activation stamps `ActivatedDate`; after it, only `Description` can change,
  and the order and its products can't be added to, changed or deleted.
- A contract is created as Draft or In Approval Process. Activating it needs
  `StartDate` and `ContractTerm`; `EndDate` is `StartDate` plus the term, less
  a day. An activated contract can change only its status (to Expired or
  Terminated), description, notice period and auto-renewal, and can't be
  deleted. Expired and terminated contracts stay that way.
- Every minute the server expires activated contracts past their end date.
  One with `AutoRenew` is first renewed into a new, activated contract. When
  a contract enters its `OwnerExpirationNotice` period (in days), its owner is
  emailed once (`ExpirationNoticeSent`).
- Accounts with orders or contracts can't be deleted.

**Actions**

| Request | Effect |
| --- | --- |
| `POST …/actions/quotes/{id}/sync` | Makes this the opportunity's synced quote: the opportunity's products are replaced by the quote's lines (a subscription line's price covers its whole term), its price book and `Amount` follow the quote, and any other quote of the opportunity stops syncing. Needs edit access to the opportunity. Returns `{"opportunityId", "lineItems"}`. Run it again after editing the quote. |
| `POST …/actions/quotes/{id}/createOrder` | From an Approved or Accepted quote, creates a Draft order with one product per line at the line's net price. `{"effectiveDate": "2027-01-01"}` is optional (default today); subscription lines end after their term. Returns `{"orderId"}` (201). |
| `POST …/actions/orders/{id}/activate` | Activates a Draft order. |
| `POST …/actions/contracts/{id}/renew` | From an Activated or Expired contract, creates a Draft contract for the same account starting the day after it ends, with `RenewedFromContractId` set. `{"contractTerm": 24}` is optional (default: the same term). Returns `{"contractId"}` (201). |
| `GET …/sobjects/Quote/{id}/document` | The quote as an HTML document: lines and totals, with only the fields the caller can read. |
| `POST …/sobjects/Quote/{id}/document` | Saves that document as an attachment on the quote. Returns `{"attachmentId"}` (201). |

---

## Bulk ingest

| Request | Effect |
| --- | --- |
| `POST …/jobs/ingest` | `{"object": "Contact", "operation": "insert"}`; `operation` is `insert`, `update`, `upsert` (with `externalIdFieldName`) or `delete`. |
| `PUT …/jobs/ingest/{id}/batches` | Uploads CSV data (`Content-Type: text/csv`). Can be called more than once. |
| `PATCH …/jobs/ingest/{id}` | `{"state": "UploadComplete"}` starts processing; `{"state": "Aborted"}` cancels. |
| `GET …/jobs/ingest` | The caller's jobs. |
| `GET …/jobs/ingest/{id}` | Job status and counters. |
| `GET …/jobs/ingest/{id}/successfulResults` | CSV: `sf__Id,sf__Created,<original columns>` |
| `GET …/jobs/ingest/{id}/failedResults` | CSV: `sf__Id,sf__Error,<original columns>` |
| `DELETE …/jobs/ingest/{id}` | Deletes a finished or aborted job. |

The first CSV row names the fields. Update and delete jobs need an `Id`
column. Rows are processed in the background through the normal record
pipeline, so validation, workflow and sharing all apply.

---

## Webhooks

Webhooks are outbound HTTP POSTs fired by workflow `Webhook` actions.

| Request | Effect |
| --- | --- |
| `GET …/webhooks` | Lists webhooks. |
| `POST …/webhooks` | `{"name": …, "url": "http://…", "secret": "…", "headers": {"X-Team": "crm"}, "active": true}` |
| `DELETE …/webhooks/{id}` | Deletes a webhook. |
| `POST …/webhooks/{id}/test` | Queues a test event. |
| `GET …/webhooks/deliveries` | Recent delivery attempts. |

Each delivery is a JSON body describing the event and the record, with
these headers:

| Header | Value |
| --- | --- |
| `X-TropiCRM-Signature` | `sha256=<hex HMAC-SHA256 of the body using the webhook secret>` |
| `X-TropiCRM-Delivery-Attempt` | Attempt number, starting at 1. |

Failed deliveries are retried with exponential backoff up to
`webhooks.max_attempts` times.

Webhooks only reach public addresses. URLs naming `localhost` or a
loopback, private, link-local or other reserved IP address are refused
when the webhook is created, and a hostname that resolves to such an
address fails at delivery. Set `webhooks.allow_private_networks = true` if
your receivers live on an internal network. Custom header names must be
valid HTTP tokens, and values can't contain line breaks.

---

## Files

### Upload — `POST …/sobjects/{object}/{id}/attachments`

The request body is the file. Name it with `X-File-Name` or `?name=`;
`Content-Type` is guessed from the name if omitted. Returns the new
Attachment's ID. Attachments share their parent's visibility.

### Download — `GET …/sobjects/Attachment/{id}/body`

Returns the file with its content type.

---

## Web-to-Lead and Web-to-Case

`POST /services/web2lead` and `POST /services/web2case` accept an HTML form
post (`application/x-www-form-urlencoded`) or JSON, without authentication.
The org must enable `webForms` in its settings.

| Parameter | Meaning |
| --- | --- |
| `oid` | Org ID (query string or form field). |
| `retURL` | Where to redirect the browser afterwards: an `http(s)` URL whose host is listed in the org setting `webFormReturnHosts` (`"example.com"`, or `"*.example.com"` for subdomains). Otherwise, or without it, the response is JSON. |
| `email`, `name` | For cases, stored as `SuppliedEmail` and `SuppliedName`. |
| any field name | Set on the new record, if it's a field users can set on a new record. Read-only, system and calculated fields, `OwnerId` (leave owners to assignment rules) and `Id` are refused with `INVALID_FIELD_FOR_INSERT_UPDATE`. |

These endpoints are rate limited per client address
(`limits.public_requests_per_minute`).

---

## Email-to-Case

Customer email becomes cases. Your mail gateway (a Postfix pipe, an inbound
mail webhook from your provider, or a script polling a mailbox) posts each
message received at the support address, raw:

```
POST /services/email2case?oid=00D…
X-Email-Token: <gateway token>
Content-Type: message/rfc822

From: Jane Customer <jane@customer.example>
Subject: Printer on fire
Message-ID: <abc@customer.example>
…
```

| Response | Meaning |
| --- | --- |
| `201` `{"caseId", "emailMessageId", "createdCase": true}` | A new case, with `Origin` Email, `SuppliedEmail`/`SuppliedName`, and the contact (and account) whose email matches the sender, when exactly one does. Assignment rules run. |
| `200` `{"caseId", "emailMessageId", "createdCase": false, "reopened"}` | A reply, filed on the case it answers. The case owner is emailed; a closed case is reopened (`Status` Working) unless `reopenClosed` is off. |
| `200` `{"duplicate": true, …}` | This `Message-ID` was filed before (gateways retry). |
| `200` `{"ignored": true}` | An auto-reply or bounce (`Auto-Submitted`, `Precedence: bulk`…) that answers no case: dropped, so out-of-office replies can't open cases or start mail loops. |
| `401 INVALID_EMAIL_TOKEN` | Email-to-Case is off for the org, or the token is wrong. |
| `400 INVALID_EMAIL` | Not a message. |

A message threads onto a case when it carries the case's thread token
(`[ref:500….a1b2c3d4e5f6]`, which replies sent from the case put in the
subject and body; the token is keyed with a per-org secret, so it can't be
forged for another case), or when its `In-Reply-To` or `References` name an
email already on a case. Multipart messages, base64 and quoted-printable
bodies, RFC 2047 headers and Latin-1 text are decoded; HTML-only mail is
converted to text; attachments are skipped. Each message is stored as an
`EmailMessage` record (`ParentId` the case; `Incoming`, `FromAddress`,
`ToAddress`, `CcAddress`, `Subject`, `TextBody`, `MessageIdentifier`,
`InReplyTo`, `References`), visible to whoever can see the case and deleted
with it.

| Request | Effect |
| --- | --- |
| `GET …/tooling/emailToCase` | Settings: `enabled`, `reopenClosed`, `defaultPriority`, `defaultOwnerId`, `tokenSet`, and the `endpoint` to give the gateway. |
| `PATCH …/tooling/emailToCase` | Changes those settings. Needs Customize Application. |
| `POST …/tooling/emailToCase/token` | Issues a new gateway token (shown once; only its hash is kept) and revokes the old one. |
| `POST …/sobjects/Case/{id}/emails` | Replies from the case: `{"body": …, "subject"?: …, "to"?: …}`. Needs edit access to the case. `to` defaults to the contact's email, then `SuppliedEmail`; the subject to "Re: " and the last subject received. Records an outgoing `EmailMessage` and queues the mail threaded onto the last message received (`In-Reply-To`, `References`). |

Set `email.reply_to` to the support address so customers' replies come back
through the gateway.

---

## Metadata deploys

Move configuration between orgs (a sandbox to production) or keep it in
version control. A package holds custom objects and fields, validation,
workflow and assignment rules, sharing defaults and profiles, with no org
ids: rules are matched by object and name, users by username, profiles by
name.

| Request | Effect |
| --- | --- |
| `GET …/tooling/metadata` | The org's package. Needs View Setup. |
| `POST …/tooling/metadata/diff` | `{"package": …, "allowDestructive"?: false}`: what a deploy would change, without changing anything. |
| `POST …/tooling/metadata/deploy` | `{"package": …, "checkOnly"?: false, "allowDestructive"?: false}`: applies it. Needs Customize Application, and Manage Users when it includes profiles. |

```json
{
  "version": 1,
  "objects": [
    {"name": "Invoice__c", "custom": true, "label": "Invoice", "sharingModel": "PublicRead",
     "fields": [{"name": "Total__c", "label": "Total", "type": "currency"}]},
    {"name": "Account", "custom": false, "fields": [{"name": "Tier__c", "type": "picklist", "picklistValues": […]}]}
  ],
  "validationRules": [{"object": "Invoice__c", "name": "No negatives", "errorConditionFormula": "Total__c < 0", "errorMessage": "…"}],
  "workflowRules": [{"object": "Account", "name": "…", "actions": [{"type": "EmailAlert", "recipient": "user:ops@example.com"}]}],
  "assignmentRules": [{"object": "Case", "name": "…", "criteria": "true", "userNames": ["agent@example.com"]}],
  "sharingDefaults": {"Invoice__c": "PublicRead"},
  "profiles": [{"name": "Support Agent", "objectPermissions": {"Case": {"read": true, "edit": true}}}]
}
```

Both answer `{"changes": [{"type", "name", "action", "detail"}], "summary":
{"create", "update", "delete"}}`. Only the sections present are compared:
leave one out to leave it alone. Missing objects, fields, rules and
profiles are created; differing ones updated. A field's label, help text,
description, picklist values, length, required, unique, external ID,
history tracking and default can change; its type, reference, formula or
roll-up definition can't (that fails with `CANNOT_MODIFY`: delete the field
and deploy it again). With `allowDestructive`, custom fields of the listed
objects and rules of the listed kinds that the package doesn't have are
deleted; objects and profiles never are.

A deploy is all or nothing: if any component fails, the response names it
(`"validationRule Invoice__c.No negatives: …"`) and nothing is changed.
`checkOnly` applies everything, so each component is checked against the
ones before it, then rolls it all back.

---

## Change data capture

Choose objects with `PUT …/tooling/changeDataCapture`
`{"entities": ["Account", "Contact"]}` (`GET` shows them). From then on,
every committed create, update, delete and undelete of their records is an
event:

```json
{
  "replayId": 1042,
  "entityName": "Account",
  "changeType": "UPDATE",
  "recordId": "001…",
  "changedFields": ["Name", "Industry", "LastModifiedDate", "SystemModstamp"],
  "fields": {"Name": "Acme 2", "Industry": null, "LastModifiedDate": "…", "SystemModstamp": "…"},
  "commitTimestamp": "2026-12-04T15:02:11.000Z",
  "commitUser": "005…"
}
```

`fields` holds the new values of the changed fields (`null` for a cleared
one): all of them for `CREATE` and `UNDELETE`, none for `DELETE`. A
rolled-back change is never an event.

### `GET …/cdc/events?replayId=<id>&limit=200&entities=Account&wait=20`

Events after `replayId`, oldest first, at most `limit` (1–2000), with
`earliestReplayId` and `latestReplayId`. `replayId=-1` (the default) starts
from now on; `-2` from the oldest event kept. `wait` (0–25 seconds) holds
the request until an event arrives: a long poll. Store the last replay id
you processed and pass it next time: replay ids only grow, and survive
restarts. Events are kept for `cdc.retention_hours` (72) up to
`cdc.max_events` (10,000) per org; asking from further back answers `410
REPLAY_ID_UNAVAILABLE`, and the reader should resynchronize (a query) and
continue from `-1`. Reading needs View All Data, since events carry field
values regardless of sharing.

---

## Audit, recent items and health

| Request | Effect |
| --- | --- |
| `GET …/setupAuditTrail?limit=100&section=Customize` | Setup changes, newest first. Needs *View Setup*. |
| `GET …/recent` | Records the caller viewed recently. |
| `GET …/tooling/healthCheck` | Security settings scored against recommended values. |
| `GET /healthz` | Liveness probe; no authentication. |
| `GET /metrics` | Request counters, latencies and per-org usage in Prometheus text format. Needs `Authorization: Bearer <token>` matching `metrics.token_sha256`, or `X-Platform-Admin-Key`. |

---

## Platform administration

Operator endpoints live under `/services/admin/v1` and take
`X-Platform-Admin-Key: <key>`, where the SHA-256 of the key is configured as
`platform.admin_key_sha256` (`tropicrm-admin hash-key` prints it). Users with
*Manage Users* can call the org-scoped endpoints for their own org.

| Request | Effect |
| --- | --- |
| `GET /services/admin/v1/orgs` | All orgs with usage figures. |
| `POST /services/admin/v1/orgs` | Creates an org (same body as signup). |
| `PATCH /services/admin/v1/orgs/{orgId}` | `{"active": false}` suspends an org; also sets `name`, `apiCallsPerDay` and `storageMb`. |
| `GET /services/admin/v1/orgs/{orgId}/users` | An org's users. |
| `POST /services/admin/v1/orgs/{orgId}/users/{userId}/password` | Resets a password and clears lockout. |
| `POST /services/admin/v1/snapshot` | Snapshots every org now. |
| `GET /services/admin/v1/stats` | Server-wide counters. |
