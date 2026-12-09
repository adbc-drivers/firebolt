<!--
Copyright (c) 2026 ADBC Drivers Contributors

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[semantic versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Changed

- **Breaking: authentication is chosen with `firebolt.auth_type`**, and each
  method has its own credential keys. The method is never inferred, so a
  credential key of another method fails `Init`. See
  [OPTIONS.md](OPTIONS.md#authentication).
  - `none` (the default): authentication disabled, as before.
  - `access_token`: `firebolt.access_token` replaces `firebolt.token`, on the
    database and per connection. A per-connection token needs a database with
    `firebolt.auth_type=access_token`.
  - `service_account` (FB2 only): `firebolt.service_account.client_id` and
    `firebolt.service_account.client_secret` replace `username`/`password` and
    `firebolt.client_id`/`firebolt.client_secret`.
  - `password`: `username` and `password` now mean a Firebolt user's name and
    password. Not supported yet; `Init` returns `ADBC_STATUS_NOT_IMPLEMENTED`.

  `firebolt.token`, `firebolt.client_id` and `firebolt.client_secret` are
  removed, with no aliases: setting one fails `Init` with `ADBC_STATUS_NOT_FOUND`.

## [0.3.1] - 2026-11-09

### Security

- **Updated curl to 8.23.0** so security scanners no longer flag the curl
  advisories reported against 8.22.0. None of them affected the driver.

## [0.3.0] - 2026-11-02

### Added

- **Compressed results.** The driver reads zstd- and lz4-compressed Arrow IPC
  results and offers both codecs to the server. The new
  `firebolt.arrow_compression` option picks the codecs offered (`any`, the
  default; `none`; or a list of `zstd`/`lz4`).

### Changed

- **SELECT results stream.** `ExecuteQuery` returns as soon as the response
  starts and batches are decoded as they are read, instead of buffering the whole
  response.
- **One result stream at a time per connection.** While a stream is open, other
  requests on the connection fail with `ADBC_STATUS_INVALID_STATE`; read the
  stream to the end or release it first. See
  [OPTIONS.md](OPTIONS.md#one-result-stream-at-a-time).
- **`firebolt.timeout_sec` bounds each wait for the server** on queries, not the
  whole request.
- **Bulk ingest holds one copy of the encoded upload** instead of two.

### Fixed

- **Errors after the HTTP 200 are reported** with the server's error text.
- **Connection entry points no longer let exceptions cross the C ABI**; they
  return `ADBC_STATUS_INTERNAL`.

## [0.2.0] - 2026-10-12

### Added

- **Native platform builds.** The generated build pipeline now produces and tests
  Linux x86_64/aarch64, macOS arm64, and Windows x86_64 drivers. Linux and macOS
  use BoringSSL (macOS verifies peers against the system keychain through Apple
  SecTrust) and Windows uses Schannel; Linux release artifacts use a
  manylinux_2_28 baseline.
- **ADBC validation suite.** Added the shared driver validation tests, Firebolt
  type-specific cases, a local Compose environment, and generated CI coverage.
- **Runtime metadata.** `AdbcConnectionGetInfo` now reports the Firebolt server's
  version from `SELECT version()` as `ADBC_INFO_VENDOR_VERSION`.
- **TLS.** Released builds now support `https://` and always verify the peer. Linux
  links BoringSSL; macOS and Windows use their native TLS backends and trust stores.
  On Linux a CA bundle is found at run time — `SSL_CERT_FILE`, then the Debian,
  RHEL and SUSE locations — or named with the new `firebolt.ssl_certificate_path`
  option. A missing bundle fails `AdbcDatabaseInit` with a message naming every
  path tried.
- **`firebolt://` URIs.** `uri` accepts `firebolt://<host>[:<port>]/[<database>]`, the
  shape of Firebolt's SDK connection string: the path names the database (an explicit
  `firebolt.database` wins) and `ssl_mode` picks the transport — `verify-full`, the
  default, or `disable` for plaintext.

- **FB2 only: Firebolt 2.0 SaaS.** Engines on version 5 or later in a 2.0 account are
  reachable with a service account (`username`/`password`, or
  `firebolt.client_id`/`client_secret`) plus `firebolt.account` and
  `firebolt.engine`. The driver exchanges the credentials for a token, resolves the
  engine through the 2.0 control plane, caches both in memory, re-authenticates once on
  a `401`, and follows a mid-session `USE ENGINE`. See
  [docs/fb2-saas.md](docs/fb2-saas.md).

### Changed

- **Smaller binary.** Unused code in the statically linked dependencies is now dropped
  at link time, and unused curl features are compiled out, so the TLS build is 3.45 MB on
  x86_64 instead of the 5.47 MB it would otherwise be (0.1.1 without TLS: 2.52 MB).
- **The driver-specific entry point is now `AdbcDriverFireboltInit`**, the name a driver
  manager derives from the driver name. `FireboltAdbcDriverInit` is no longer exported
  (only `Adbc*` symbols are); a manifest with `entrypoint = "FireboltAdbcDriverInit"`
  must switch to the new name or drop the line — `AdbcDriverInit` still works.
- **The library is `libadbc_driver_firebolt` with the platform extension** (was
  `libfirebolt_adbc.so`), the
  Foundry file name from which a driver manager derives `AdbcDriverFireboltInit`. Releases
  ship one `firebolt_<platform>_<arch>_<version>.tar.gz` per target holding the
  library, a combined project and third-party `LICENSE.txt`, and `NOTICE.txt`, instead
  of a renamed `.so` per architecture.
- **Driver options are named `firebolt.*`** (`firebolt.token`, `firebolt.database`,
  `firebolt.timeout_sec`, `firebolt.ssl_certificate_path`) instead of `adbc.firebolt.*`,
  per the Foundry option-naming rule.
- **Server session parameters use `firebolt.session.*`.** The driver strips this
  prefix before forwarding the parameter; unrelated unknown options now return
  `ADBC_STATUS_NOT_IMPLEMENTED` instead of being silently accepted.
- **FB2 only:** `username` and `password` are no longer accepted and ignored. They are
  FB2 SaaS (Legacy) mode credentials now, so setting them without
  `firebolt.account` fails `AdbcDatabaseInit` with `ADBC_STATUS_INVALID_ARGUMENT`.
- **curl 8.22.0** (was 8.8.0). On macOS, TLS moves from Secure Transport, which curl
  8.15 removed and which stops at TLS 1.2, to BoringSSL with Apple SecTrust: TLS 1.3,
  and certificates are still trusted from the system keychain.
- **Host names resolve through the operating system on every platform.** Linux used
  c-ares, which reads only `/etc/resolv.conf` and `/etc/hosts`; it now uses
  `getaddrinfo` like macOS and Windows, so nsswitch, systemd-resolved and VPN split
  DNS apply. c-ares is no longer a dependency.

## [0.1.1] - 2026-08-11

### Added

- **Query parameter binding.** `cursor.execute(sql, params)` and
  `cursor.executemany(sql, rows)` bind `$1`, `$2`, … through the `query_parameters`
  setting: server-side substitution, one request per row. Scalars keep their type
  (`BIGINT`/`DOUBLE`/`BOOLEAN`/untyped `NULL`; dates, timestamps and decimals as exact
  text); `binary` and nested types return `ADBC_STATUS_NOT_IMPLEMENTED`.
- **Named parameter binding** via `adbc.statement.bind_by_name`, set by Python dbapi for
  dict params: names map to `param('name')` as `TEXT`, and positional `$N` names are
  always sent too, so a stale option cannot leave placeholders unbound.
- **`AdbcStatementGetParameterSchema`** (`cursor.adbc_prepare`) reports the types from
  `execution_mode=describe_parameters`, without executing or caching, and without the
  transaction session params. `AdbcStatementPrepare` issues no request.

### Fixed

- Bound parameters no longer round-trip through Arrow IPC: only the ingest path encodes
  IPC, at execution. Saves an encode plus decode per parameterised execution, and
  `string_view` columns can now be bound (ingest still cannot take them).
- Ingest options set without `adbc.ingest.target_table` now fail with
  `ADBC_STATUS_INVALID_STATE` instead of being discarded. The target table routes bound
  data to the ingest path, so a missing or misspelled one turned an ingest into one
  parameterised execution of the caller's SQL per bound row.
- `adbc.ingest.mode` now defaults to `adbc.ingest.mode.create`, as ADBC and
  [OPTIONS.md](OPTIONS.md) specify, rather than to append. Reachable only through the
  low-level API — `Cursor.adbc_ingest()` always sends a mode — where an ingest without
  one failed with "table does not exist" instead of creating the table.
- Executing a bulk ingest overwrote the statement's own SQL text with the generated
  `INSERT`, leaving the statement unusable for re-execution.

## [0.1.0]

First release. The driver already implemented queries, bulk ingest, metadata, and
transactions.

### Known limitations

See [README.md](README.md#supported-today). In short: plaintext `http://` only
(no TLS in this build), authentication-disabled engines plus an optional
pre-obtained bearer token, no discovery-based OAuth, Linux only, and no
parameterized queries.

[Unreleased]: https://github.com/adbc-drivers/firebolt/compare/v0.3.1...HEAD
[0.3.1]: https://github.com/adbc-drivers/firebolt/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/adbc-drivers/firebolt/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/adbc-drivers/firebolt/compare/v0.1.1...v0.2.0
[0.1.1]: https://github.com/adbc-drivers/firebolt/releases/tag/v0.1.1
