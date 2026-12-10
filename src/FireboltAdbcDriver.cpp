// Copyright (c) 2026 ADBC Drivers Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//         http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "ArrowIpcStream.h"
#include "DescribeParameters.h"
#include "FireboltAdbcConnection.h"
#include "FireboltAdbcDatabase.h"
#include "FireboltAdbcMetadata.h"
#include "FireboltAdbcStatement.h"
#include "FireboltUri.h"
#include "HttpClient.h"
#include "IngestSqlBuilder.h"
#include "QueryParameters.h"
#include "ScopeGuard.h"
#include "StringUtils.h"
#include "TlsConfig.h"
#include "adbc.h"
#include "fb2/Fb2LegacyMode.h"

#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <curl/curl.h>

namespace firebolt::adbc
{

// ============================================================
// Utility helpers
// ============================================================

// SQL identifier quoting, table qualification, and Arrow→Firebolt type mapping
// helpers live in IngestSqlBuilder.{h,cpp}.

// The Arrow IPC compression codecs nanoarrow is built with (CMakeLists.txt).
constexpr const char * ALL_ARROW_CODECS = "zstd, lz4";

// The codec list a firebolt.arrow_compression value offers, joined by ", " (empty
// for none); nullopt for a value that is not "any", "none" or a list of distinct
// codecs from ALL_ARROW_CODECS.
static std::optional<std::string> ParseArrowCodecs(const std::string & value)
{
    if (value == "any")
        return ALL_ARROW_CODECS;
    if (value == "none")
        return "";
    if (value.empty() || value.back() == ',')
        return std::nullopt;
    std::vector<std::string> codecs;
    std::istringstream list(value);
    for (std::string codec; std::getline(list, codec, ',');)
    {
        trim(codec);
        if ((codec != "zstd" && codec != "lz4") || std::find(codecs.begin(), codecs.end(), codec) != codecs.end())
            return std::nullopt;
        codecs.push_back(codec);
    }
    std::string joined;
    for (const std::string & codec : codecs)
        joined += (joined.empty() ? "" : ", ") + codec;
    return joined;
}

static AdbcStatusCode SetError(AdbcError * e, AdbcStatusCode code, const std::string & msg)
{
    if (e)
    {
        e->message = duplicateString(msg);
        e->release = [](AdbcError * err) {
            free(err->message);
            err->message = nullptr;
            err->release = nullptr;
        };
        e->vendor_code = 0;
    }
    return code;
}

static AdbcStatusCode HttpRespToStatus(const HttpResponse & resp, AdbcError * error)
{
    if (!resp.transfer.ok())
        return SetError(error, resp.transfer.code, resp.transfer.message);
    if (resp.http_code == 401 || resp.http_code == 403)
        return SetError(error, ADBC_STATUS_UNAUTHORIZED, "HTTP " + std::to_string(resp.http_code) + ": " + resp.error_message);
    if (resp.http_code >= 400 && resp.http_code < 500)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "HTTP " + std::to_string(resp.http_code) + ": " + resp.error_message);
    if (resp.http_code >= 500)
        return SetError(error, ADBC_STATUS_IO, "HTTP " + std::to_string(resp.http_code) + ": " + resp.error_message);
    return ADBC_STATUS_OK;
}

static AdbcStatusCode ReadSingleStringPayload(std::vector<uint8_t> body, const std::string & context, std::string & out, AdbcError * error);

static AdbcStatusCode IngestHttpRespToStatus(const HttpResponse & resp, IngestMode mode, AdbcError * error)
{
    const bool appending = mode == IngestMode::Append || mode == IngestMode::CreateAppend;
    const bool column_missing_from_target = resp.error_message.find("does not exist in the target INSERT table") != std::string::npos;
    const bool create_target_exists = mode == IngestMode::Create && resp.error_message.find("already exists") != std::string::npos;
    const bool already_exists = (appending && column_missing_from_target) || create_target_exists;
    if (resp.transfer.ok() && resp.http_code >= 400 && resp.http_code < 500 && already_exists)
    {
        return SetError(error, ADBC_STATUS_ALREADY_EXISTS, "HTTP " + std::to_string(resp.http_code) + ": " + resp.error_message);
    }
    return HttpRespToStatus(resp, error);
}

// Case-insensitive check that `url` begins with `scheme` (URI schemes are
// case-insensitive per RFC 3986 §3.1).
static bool hasSchemePrefix(const std::string & url, const char * scheme)
{
    const size_t n = strlen(scheme);
    if (url.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i)
    {
        const char actual = url[i] >= 'A' && url[i] <= 'Z' ? static_cast<char>(url[i] - 'A' + 'a') : url[i];
        const char expected = scheme[i] >= 'A' && scheme[i] <= 'Z' ? static_cast<char>(scheme[i] - 'A' + 'a') : scheme[i];
        if (actual != expected)
            return false;
    }
    return true;
}

// Whether the libcurl we are linked against can speak TLS.  Asked of libcurl
// rather than tracked as a build-time define so the answer always matches the
// library actually loaded.
static bool curlSupportsTls()
{
    const curl_version_info_data * v = curl_version_info(CURLVERSION_NOW);
    return v != nullptr && (v->features & CURL_VERSION_SSL) != 0;
}

// Apply server-advertised session updates only when the response succeeded.
// See applySessionUpdatesIfSuccess in HttpClient.h for the rationale — a 5xx
// or 4xx response can be from a MITM or a generic-error proxy, so its
// session-state hints are untrusted.
static void ApplySessionUpdates(FireboltConnection * conn, const HttpResponse & resp)
{
    applySessionUpdatesIfSuccess(conn->session_params, resp);
    // Only FB2 mode ever sets a new endpoint (Firebolt-Update-Endpoint).
    if (resp.isSuccess() && !resp.new_endpoint.empty())
        conn->url = resp.new_endpoint;
}

// ADBC 1.1.0 predates this option, so the vendored adbc.h does not declare it, but
// driver managers send it (adbc_driver_manager 1.8.0,
// StatementOptions.BIND_BY_NAME).
#define FIREBOLT_ADBC_STATEMENT_OPTION_BIND_BY_NAME "adbc.statement.bind_by_name"

// Firebolt query settings the driver sets per request.  They travel as URL query
// parameters, the same channel session parameters use.
static constexpr const char * QUERY_PARAMETERS_SETTING = "query_parameters";
static constexpr const char * EXECUTION_MODE_SETTING = "execution_mode";
static constexpr const char * DESCRIBE_PARAMETERS_MODE = "describe_parameters";
static constexpr std::string_view SESSION_OPTION_PREFIX = "firebolt.session.";

// Session parameters the engine uses to keep a statement inside an open
// transaction.  Set by the server through Firebolt-Update-Parameters after BEGIN.
static constexpr const char * TRANSACTION_ID_PARAM = "transaction_id";
static constexpr const char * TRANSACTION_SEQUENCE_PARAM = "transaction_sequence_id";

static AdbcStatusCode UnknownOption(const char * scope, const char * key, AdbcError * error)
{
    if (!key)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, std::string(scope) + " option key is null");
    return SetError(error, ADBC_STATUS_NOT_FOUND, std::string("Unknown ") + scope + " option '" + key + "'");
}

// ============================================================
// curl global init / cleanup (once per process)
// ============================================================

static void initCurl()
{
    struct CurlGlobalState
    {
        CurlGlobalState() { curl_global_init(CURL_GLOBAL_ALL); }
        ~CurlGlobalState() { curl_global_cleanup(); }
    };
    static const CurlGlobalState state;
    (void)state;
}

// Execute a simple SQL statement (no result rows expected).
// Used for BEGIN / COMMIT / ROLLBACK.
static AdbcStatusCode RunSimpleSql(FireboltConnection * conn, const char * sql, AdbcError * error)
{
    auto resp = conn->http->executeQuery(sql, conn->session_params);
    ApplySessionUpdates(conn, resp);
    if (!resp.isSuccess())
        return HttpRespToStatus(resp, error);
    return ADBC_STATUS_OK;
}

static AdbcStatusCode RunIngestPreSql(FireboltConnection * conn, const std::string & sql, IngestMode mode, AdbcError * error)
{
    auto resp = conn->http->executeQuery(sql, conn->session_params);
    ApplySessionUpdates(conn, resp);
    if (!resp.isSuccess())
        return IngestHttpRespToStatus(resp, mode, error);
    return ADBC_STATUS_OK;
}

// ============================================================
// Arrow IPC serialisation helper for StatementBind / BindStream
// Serialises an ArrowArrayStream into Arrow IPC stream bytes using nanoarrow.
// ============================================================

// Replaces the contents of `out` with the stream's IPC bytes; empty on failure.
static std::string SerializeArrayStream(ArrowArrayStream * stream, ArrowBuffer * out)
{
    ArrowBufferReset(out);
    // ArrowIpcOutputStreamInitBuffer stores a pointer to `out` (does NOT take ownership).
    // ArrowIpcWriterInit takes ownership of the output stream via ArrowIpcOutputStreamMove.
    // After ArrowIpcWriterReset, `out` is still valid and holds the written IPC bytes.
    ArrowIpcOutputStream out_stream{};
    if (ArrowIpcOutputStreamInitBuffer(&out_stream, out) != 0)
        return "ArrowIpcOutputStreamInitBuffer failed";

    ArrowIpcWriter writer{};
    if (ArrowIpcWriterInit(&writer, &out_stream) != 0)
    {
        if (out_stream.release)
            out_stream.release(&out_stream);
        return "ArrowIpcWriterInit failed";
    }
    // writer owns out_stream now; out_stream.release should not be called separately

    ArrowError error{};
    int rc = ArrowIpcWriterWriteArrayStream(&writer, stream, &error);
    ArrowIpcWriterReset(&writer); // releases writer + out_stream (not `out`)

    if (rc != 0)
    {
        ArrowBufferReset(out);
        return std::string("ArrowIpcWriterWriteArrayStream: ") + error.message;
    }
    return {};
}

// Encode the bound batches as the Arrow IPC stream the multipart ingest uploads as
// data.arrow.  The ingest path is the only caller; query parameters are read
// straight out of the arrays.
//
// Consumes the batches — ArrowBasicArrayStreamSetArray takes ownership of each, and
// the payload is single-use.  The stream takes ownership of its schema too, hence
// the copy: buildIngestSql still needs the statement's own.
static AdbcStatusCode SerializeBoundData(BoundData & bound, nanoarrow::UniqueBuffer & out, AdbcError * error)
{
    // Reachable in append mode, the one mode buildIngestSql needs no schema for.
    if (!bound.schema->release)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Bound data has no schema; nothing can be uploaded");

    nanoarrow::UniqueSchema schema_copy;
    if (ArrowSchemaDeepCopy(bound.schema.get(), schema_copy.get()) != 0)
        return SetError(error, ADBC_STATUS_INTERNAL, "ArrowSchemaDeepCopy failed");

    nanoarrow::UniqueArrayStream stream;
    if (ArrowBasicArrayStreamInit(stream.get(), schema_copy.get(), static_cast<int64_t>(bound.batches.size())) != 0)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "ArrowBasicArrayStreamInit failed");

    for (size_t i = 0; i < bound.batches.size(); ++i)
        ArrowBasicArrayStreamSetArray(stream.get(), static_cast<int64_t>(i), bound.batches[i].get());
    bound.batches.clear();

    std::string err = SerializeArrayStream(stream.get(), out.get());
    if (!err.empty())
        return SetError(error, ADBC_STATUS_INTERNAL, err);
    return ADBC_STATUS_OK;
}

// ============================================================
// Database
// ============================================================

static AdbcStatusCode DatabaseNew(AdbcDatabase * db, AdbcError * error)
{
    if (!db)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "AdbcDatabase is null");
    try
    {
        db->private_data = new FireboltDatabase();
        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode DatabaseGetOption(AdbcDatabase * db, const char * key, char * /*value*/, size_t * /*length*/, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    return UnknownOption("database", key, error);
}

static AdbcStatusCode
DatabaseGetOptionBytes(AdbcDatabase * db, const char * key, uint8_t * /*value*/, size_t * /*length*/, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    return UnknownOption("database", key, error);
}

static AdbcStatusCode DatabaseGetOptionDouble(AdbcDatabase * db, const char * key, double * /*value*/, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    return UnknownOption("database", key, error);
}

static AdbcStatusCode DatabaseGetOptionInt(AdbcDatabase * db, const char * key, int64_t * /*value*/, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    return UnknownOption("database", key, error);
}

// Refuse an option, but not necessarily right now.
//
// A driver manager collects options set before the driver is even loaded and
// replays them from inside AdbcDatabaseInit.  The failure path of that replay in
// adbc-driver-manager (through at least 1.8.0) copies the driver's error with
//
//     error->message = new char[strlen(src)];  error->message[strlen(src)] = '\0';
//
// — a one-byte heap overflow that aborts the host process.  No driver had
// exercised it, because drivers conventionally accept and discard unknown
// options.  Reporting from DatabaseInit instead keeps the diagnostic and avoids
// that path: the manager forwards Init's error struct through untouched.
//
// Once the database is initialised there is no replay involved, so an option set
// after that point is refused immediately.
static AdbcStatusCode RejectOption(FireboltDatabase * fdb, AdbcError * error, AdbcStatusCode code, std::string message)
{
    if (fdb->initialized)
        return SetError(error, code, message);
    if (fdb->option_error.ok())
        fdb->option_error = {code, std::move(message)};
    return ADBC_STATUS_OK;
}

static AdbcStatusCode DatabaseSetOption(AdbcDatabase * db, const char * key, const char * value, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    auto * fdb = static_cast<FireboltDatabase *>(db->private_data);
    if (!key)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option key is null");
    const std::string k(key);
    const std::string v(value ? value : "");
    // DatabaseInit validates the endpoint and picks the CA bundle from the first
    // two, and checks the auth method against its credentials.  A change after it
    // would bypass that — an http:// database switched to https:// would have no
    // CA bundle at all — so refuse rather than half-apply.
    if (fdb->initialized
        && (k == ADBC_OPTION_URI || k == "firebolt.ssl_certificate_path" || k == "firebolt.auth_type" || k == ADBC_OPTION_USERNAME
            || k == ADBC_OPTION_PASSWORD || k == "firebolt.access_token"))
        return SetError(
            error,
            ADBC_STATUS_INVALID_STATE,
            "Option '" + k + "' must be set before AdbcDatabaseInit; open a new database to use another value");
    if (fb2::isOption(k))
    {
        // FB2 SaaS (Legacy) mode hook: the mode owns its keys and checks them at Init.
        if (fdb->initialized)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Option '" + k + "' must be set before AdbcDatabaseInit");
        if (!fdb->fb2)
            fdb->fb2 = std::make_shared<fb2::Fb2LegacyMode>();
        Status status = fdb->fb2->setOption(k, v);
        return status.ok() ? ADBC_STATUS_OK : RejectOption(fdb, error, status.code, status.message);
    }
    if (k == ADBC_OPTION_URI)
        fdb->url = v;
    else if (k == "firebolt.auth_type")
    {
        std::optional<AuthType> auth_type = parseAuthType(v);
        if (!auth_type)
            return RejectOption(
                fdb,
                error,
                ADBC_STATUS_INVALID_ARGUMENT,
                "Option 'firebolt.auth_type' must be one of none, password, service_account or access_token; got '" + v + "'");
        fdb->auth_type = *auth_type;
    }
    else if (k == ADBC_OPTION_USERNAME)
        fdb->username = v;
    else if (k == ADBC_OPTION_PASSWORD)
        fdb->password = v;
    else if (k == "firebolt.access_token")
        fdb->token = v;
    else if (k == "firebolt.database")
        fdb->database = v;
    else if (k == "firebolt.ssl_certificate_path")
        fdb->ssl_certificate_path = v;
    else if (k == "firebolt.arrow_compression")
    {
        std::optional<std::string> codecs = ParseArrowCodecs(v);
        if (!codecs)
            return RejectOption(
                fdb,
                error,
                ADBC_STATUS_INVALID_ARGUMENT,
                std::string("Option 'firebolt.arrow_compression' must be 'any', 'none' or a comma-separated list of codecs from '")
                    + ALL_ARROW_CODECS + "'; got '" + v + "'");
        fdb->arrow_codecs = *codecs;
    }
    else if (k == "firebolt.timeout_sec")
    {
        // std::stol throws on non-numeric and out-of-range input.  Letting that
        // propagate would unwind through the C ABI into a driver manager with no
        // handler, aborting the host process (a Python interpreter, an R session)
        // over a mistyped option.
        long parsed = 0;
        try
        {
            size_t consumed = 0;
            parsed = std::stol(v, &consumed);
            if (consumed != v.size())
                throw std::invalid_argument("trailing characters");
        }
        catch (const std::exception &)
        {
            return RejectOption(
                fdb,
                error,
                ADBC_STATUS_INVALID_ARGUMENT,
                "Option 'firebolt.timeout_sec' must be a whole number of seconds (0 disables the timeout); got '" + v + "'");
        }
        if (parsed < 0)
            return RejectOption(
                fdb,
                error,
                ADBC_STATUS_INVALID_ARGUMENT,
                "Option 'firebolt.timeout_sec' must not be negative (0 disables the timeout); got '" + v + "'");
        fdb->timeout_sec = parsed;
    }
    else if (k.rfind("firebolt.", 0) == 0)
    {
        // A misspelled driver option is a configuration bug.  Accepting it
        // silently produced connections that used the server's defaults with no
        // diagnostic anywhere.
        return RejectOption(fdb, error, ADBC_STATUS_NOT_FOUND, "Unknown Firebolt database option '" + k + "'");
    }
    else
    {
        return RejectOption(fdb, error, ADBC_STATUS_NOT_IMPLEMENTED, "Unsupported database option '" + k + "'");
    }
    return ADBC_STATUS_OK;
}

// Each credential key belongs to one firebolt.auth_type, and the method is never
// inferred from the credentials: a key of another method is an error, and so is a
// missing one.  The service-account keys belong to FB2 mode, which checks them.
static Status ValidateAuthOptions(const FireboltDatabase & fdb)
{
    struct Credential
    {
        std::string_view key;
        AuthType owner;
        const std::string & value;
    };
    const std::array<Credential, 3> credentials = {{
        {ADBC_OPTION_USERNAME, AuthType::Password, fdb.username},
        {ADBC_OPTION_PASSWORD, AuthType::Password, fdb.password},
        {"firebolt.access_token", AuthType::AccessToken, fdb.token},
    }};
    for (const Credential & credential : credentials)
    {
        if (credential.value.empty())
        {
            if (credential.owner == fdb.auth_type)
                return {
                    ADBC_STATUS_INVALID_ARGUMENT,
                    "firebolt.auth_type=" + std::string(authTypeName(fdb.auth_type)) + " needs option '" + std::string(credential.key)
                        + "'"};
        }
        else if (credential.owner != fdb.auth_type)
        {
            return {
                ADBC_STATUS_INVALID_ARGUMENT,
                "Option '" + std::string(credential.key) + "' needs firebolt.auth_type=" + std::string(authTypeName(credential.owner))
                    + "; firebolt.auth_type is " + std::string(authTypeName(fdb.auth_type))};
        }
    }
    if (fdb.auth_type == AuthType::ServiceAccount && !(fdb.fb2 && fdb.fb2->requested()))
        return {
            ADBC_STATUS_INVALID_ARGUMENT,
            "firebolt.auth_type=service_account is for Firebolt 2.0 SaaS: set firebolt.account, firebolt.engine and the "
            "firebolt.service_account.* credentials"};
    return {};
}

// FB2 SaaS (Legacy) mode hook: DatabaseInit for a database with FB2 options.
// Every FB2 host is https-only, so TLS and a CA bundle are prerequisites; the
// mode then validates its options, authenticates and resolves the engine URL.
static AdbcStatusCode InitFb2LegacyMode(FireboltDatabase * fdb, AdbcError * error)
{
    if (!curlSupportsTls())
        return SetError(
            error, ADBC_STATUS_INVALID_ARGUMENT, "FB2 SaaS mode needs TLS, but this driver was built without it (-DWITH_SSL=OFF)");
    CaBundleResult ca = resolveCaBundle(fdb->ssl_certificate_path);
    if (!ca.status.ok())
        return SetError(error, ca.status.code, ca.status.message);
    fdb->ca_bundle_path = ca.path;

    initCurl();
    fb2::InitInputs inputs{fdb->auth_type, fdb->url, fdb->token, fdb->database, fdb->ca_bundle_path, fdb->timeout_sec};
    std::string endpoint;
    Status status = fdb->fb2->init(inputs, endpoint);
    if (!status.ok())
        return SetError(error, status.code, status.message);
    fdb->url = endpoint;
    fdb->initialized = true;
    return ADBC_STATUS_OK;
}

static AdbcStatusCode DatabaseInit(AdbcDatabase * db, AdbcError * error)
{
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    auto * fdb = static_cast<FireboltDatabase *>(db->private_data);

    // An option rejected before Init is reported here — see RejectOption.
    if (!fdb->option_error.ok())
        return SetError(error, fdb->option_error.code, fdb->option_error.message);

    if (Status status = ValidateAuthOptions(*fdb); !status.ok())
        return SetError(error, status.code, status.message);

    // FB2 SaaS (Legacy) mode hook: the mode resolves the endpoint itself.
    if (fdb->fb2 && fdb->fb2->requested())
        return InitFb2LegacyMode(fdb, error);

    // Checked and named, but the client_credentials grant it needs is not built yet.
    if (fdb->auth_type == AuthType::Password)
        return SetError(
            error,
            ADBC_STATUS_NOT_IMPLEMENTED,
            "firebolt.auth_type=password is not supported yet; pass a bearer token with firebolt.auth_type=access_token instead");

    if (fdb->url.empty())
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Database 'uri' option is required");

    // firebolt:// is the driver's own scheme (the one a driver manager maps to
    // this driver); it resolves to the HTTP endpoint every request goes to.  The
    // path names the database, and an explicit firebolt.database option wins.
    auto parsed = parseFireboltUri(fdb->url);
    if (const auto * uri_error = std::get_if<Status>(&parsed))
        return SetError(error, uri_error->code, uri_error->message);
    auto * uri = std::get_if<FireboltUri>(&parsed);
    const bool from_firebolt_uri = uri != nullptr;
    const std::string & endpoint = from_firebolt_uri ? uri->endpoint : fdb->url;

    // Validate the endpoint here rather than letting libcurl reject it on the
    // first query, where the failure reads as a network error ("Unsupported
    // protocol") with nothing pointing back at the option that caused it.
    const bool is_http = hasSchemePrefix(endpoint, "http://");
    const bool is_https = hasSchemePrefix(endpoint, "https://");
    if (!is_http && !is_https)
        return SetError(
            error,
            ADBC_STATUS_INVALID_ARGUMENT,
            "Database 'uri' must start with firebolt://, http:// or https://; got '" + endpoint
                + "'. For example firebolt://localhost:3473/my_db?ssl_mode=disable or http://localhost:3473");
    if (is_https && !curlSupportsTls())
        return SetError(
            error,
            ADBC_STATUS_INVALID_ARGUMENT,
            from_firebolt_uri
                ? "Database 'uri' asks for TLS (ssl_mode defaults to verify-full) but this driver was built without TLS support. "
                  "Add ?ssl_mode=disable to reach a plaintext endpoint, or rebuild the driver with -DWITH_SSL=ON."
                : "Database 'uri' is https:// but this driver was built without TLS support, so it can only reach plaintext http:// "
                  "endpoints. Use an http:// endpoint, or rebuild the driver with -DWITH_SSL=ON.");

    // Pick the CA bundle now: the build disables curl's baked-in path, which
    // names the builder image's layout rather than this host's.  A configured
    // bundle is checked even for http://, so a typo is caught either way.
    if (is_https || !fdb->ssl_certificate_path.empty())
    {
        CaBundleResult ca = resolveCaBundle(fdb->ssl_certificate_path);
        if (!ca.status.ok())
            return SetError(error, ca.status.code, ca.status.message);
        fdb->ca_bundle_path = ca.path;
    }

    // Written last: a failed Init must leave the options as the caller set them.
    if (from_firebolt_uri)
    {
        fdb->url = std::move(uri->endpoint);
        if (fdb->database.empty())
            fdb->database = std::move(uri->database);
    }

    initCurl();
    fdb->initialized = true;
    return ADBC_STATUS_OK;
}

static AdbcStatusCode DatabaseRelease(AdbcDatabase * db, AdbcError * /*error*/)
{
    if (!db || !db->private_data)
        return ADBC_STATUS_OK;
    delete static_cast<FireboltDatabase *>(db->private_data);
    db->private_data = nullptr;
    return ADBC_STATUS_OK;
}

// ============================================================
// Connection
// ============================================================

static AdbcStatusCode ConnectionNew(AdbcConnection * conn, AdbcError * error)
{
    if (!conn)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "AdbcConnection is null");
    try
    {
        conn->private_data = new FireboltConnection();
        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

// A per-connection token replaces the database's own, so it is only meaningful
// when the database authenticates with one.
static std::string AccessTokenNeedsAccessTokenDatabase(const FireboltDatabase & fdb)
{
    return "Connection option 'firebolt.access_token' needs a database with firebolt.auth_type=access_token; its "
           "firebolt.auth_type is "
        + std::string(authTypeName(fdb.auth_type));
}

static AdbcStatusCode ConnectionSetOption(AdbcConnection * conn, const char * key, const char * value, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        auto * fc = static_cast<FireboltConnection *>(conn->private_data);
        if (!key)
            return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option key is null");
        const std::string k(key);
        const std::string v(value ? value : "");

        if (k == ADBC_CONNECTION_OPTION_AUTOCOMMIT)
        {
            // ADBC canonicalises exactly two values for a boolean option.  Treating
            // "anything that is not false" as true made "0", "FALSE" and any typo
            // silently mean autocommit ON — and this is the one option where
            // misreading the value changes durability rather than just behaviour:
            // the caller believes they are inside a transaction while every
            // statement is being committed as it executes.  Refuse instead.
            if (v != ADBC_OPTION_VALUE_ENABLED && v != ADBC_OPTION_VALUE_DISABLED)
                return SetError(
                    error,
                    ADBC_STATUS_INVALID_ARGUMENT,
                    "Option '" + k + "' must be exactly \"" + ADBC_OPTION_VALUE_ENABLED + "\" or \"" + ADBC_OPTION_VALUE_DISABLED
                        + "\"; got '" + v + "'");

            const bool want_autocommit = (v == ADBC_OPTION_VALUE_ENABLED);
            if (want_autocommit && !fc->autocommit && fc->in_transaction && fc->http)
            {
                // Switching back to autocommit while inside a transaction: commit it.
                AdbcStatusCode rc = RunSimpleSql(fc, "COMMIT", error);
                if (rc != ADBC_STATUS_OK)
                    return rc;
                fc->in_transaction = false;
            }
            fc->autocommit = want_autocommit;
            return ADBC_STATUS_OK;
        }
        if (k == "firebolt.access_token")
        {
            if (fc->db && fc->db->auth_type != AuthType::AccessToken)
                return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, AccessTokenNeedsAccessTokenDatabase(*fc->db));
            // Update the bearer token used in the Authorization header.  Stored
            // per-connection (NOT on the shared FireboltDatabase) so two
            // connections sharing the same AdbcDatabase keep independent
            // identities.  HttpClient holds a const reference to this
            // FireboltConnection and reads conn_.token live on each request, so
            // no sync call is needed.  Never written into session_params: those
            // are URL-encoded into the query string on every request and would
            // leak the JWT into proxy and server access logs.
            fc->token = v;
            return ADBC_STATUS_OK;
        }

        if (k.rfind(SESSION_OPTION_PREFIX, 0) == 0 && k.size() > SESSION_OPTION_PREFIX.size())
        {
            fc->session_params[k.substr(SESSION_OPTION_PREFIX.size())] = v;
            return ADBC_STATUS_OK;
        }
        return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "Unsupported connection option '" + k + "'");
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionInit(AdbcConnection * conn, AdbcDatabase * db, AdbcError * error)
{
    if (!conn || !conn->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    if (!db || !db->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    auto * fc = static_cast<FireboltConnection *>(conn->private_data);
    auto * fdb = static_cast<FireboltDatabase *>(db->private_data);
    if (!fdb->initialized)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Database not initialized");
    if (!fc->token.empty() && fdb->auth_type != AuthType::AccessToken)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, AccessTokenNeedsAccessTokenDatabase(*fdb));
    try
    {
        fc->db = fdb;
        // Initialise the per-connection token from the database default,
        // unless the caller already set a per-connection token via
        // ConnectionSetOption("firebolt.access_token") between New and Init —
        // ADBC permits options to be applied before Init, and silently
        // dropping that token would fall back to the database identity.
        // Subsequent ConnectionSetOption("firebolt.access_token") on this
        // connection only mutates fc->token, never fdb->token.
        if (fc->token.empty())
            fc->token = fdb->token;
        fc->url = fdb->url;
        // FB2 SaaS (Legacy) mode hook: connections share the database's mode.
        if (fdb->fb2 && fdb->fb2->requested())
            fc->fb2 = fdb->fb2;
        // HttpClient borrows a reference to this FireboltConnection and
        // reads token / url / database / timeout live on every request.
        // No need to seed or replay anything — the connection is the
        // single source of truth.
        fc->http = std::make_unique<HttpClient>(*fc);
        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode CopyOptionString(const std::string & option_value, char * value, size_t * length, AdbcError * error)
{
    if (!length)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option length is null");

    const size_t available_length = *length;
    const size_t required_length = option_value.size() + 1;
    *length = required_length;
    if (available_length < required_length)
        return ADBC_STATUS_OK;
    if (!value)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option value buffer is null");

    memcpy(value, option_value.c_str(), required_length);
    return ADBC_STATUS_OK;
}

static AdbcStatusCode QueryConnectionStringOption(
    FireboltConnection * conn, const std::string & sql, const std::string & option_name, std::string & out, AdbcError * error)
{
    auto resp = conn->http->executeQuery(sql, conn->session_params);
    ApplySessionUpdates(conn, resp);
    if (!resp.isSuccess())
        return HttpRespToStatus(resp, error);
    return ReadSingleStringPayload(std::move(resp.body), option_name, out, error);
}

static AdbcStatusCode ConnectionGetOption(AdbcConnection * conn, const char * key, char * value, size_t * length, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        auto * fc = static_cast<FireboltConnection *>(conn->private_data);
        if (!fc->http)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        if (!key)
            return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option key is null");

        std::lock_guard<std::mutex> lock(fc->get_option_mutex);
        std::string option_value;
        AdbcStatusCode status = ADBC_STATUS_OK;
        if (strcmp(key, ADBC_CONNECTION_OPTION_CURRENT_CATALOG) == 0)
        {
            status = QueryConnectionStringOption(fc, "SELECT current_database()", key, option_value, error);
        }
        else if (strcmp(key, ADBC_CONNECTION_OPTION_CURRENT_DB_SCHEMA) == 0)
        {
            status = QueryConnectionStringOption(fc, "SELECT current_schema()", key, option_value, error);
        }
        else if (strcmp(key, ADBC_CONNECTION_OPTION_AUTOCOMMIT) == 0)
        {
            option_value = fc->autocommit ? ADBC_OPTION_VALUE_ENABLED : ADBC_OPTION_VALUE_DISABLED;
        }
        else if (std::string_view(key).rfind(SESSION_OPTION_PREFIX, 0) == 0 && std::string_view(key).size() > SESSION_OPTION_PREFIX.size())
        {
            const std::string parameter_name{std::string_view(key).substr(SESSION_OPTION_PREFIX.size())};
            const auto parameter = fc->session_params.find(parameter_name);
            if (parameter == fc->session_params.end())
                return UnknownOption("connection", key, error);
            option_value = parameter->second;
        }
        else
        {
            return UnknownOption("connection", key, error);
        }

        if (status != ADBC_STATUS_OK)
            return status;
        return CopyOptionString(option_value, value, length, error);
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode
ConnectionGetOptionBytes(AdbcConnection * conn, const char * key, uint8_t * /*value*/, size_t * /*length*/, AdbcError * error)
{
    if (!conn || !conn->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    return UnknownOption("connection", key, error);
}

static AdbcStatusCode ConnectionGetOptionDouble(AdbcConnection * conn, const char * key, double * /*value*/, AdbcError * error)
{
    if (!conn || !conn->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    return UnknownOption("connection", key, error);
}

static AdbcStatusCode ConnectionGetOptionInt(AdbcConnection * conn, const char * key, int64_t * /*value*/, AdbcError * error)
{
    if (!conn || !conn->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    return UnknownOption("connection", key, error);
}

static AdbcStatusCode ConnectionRelease(AdbcConnection * conn, AdbcError * /*error*/)
{
    if (!conn || !conn->private_data)
        return ADBC_STATUS_OK;
    delete static_cast<FireboltConnection *>(conn->private_data);
    conn->private_data = nullptr;
    return ADBC_STATUS_OK;
}

static AdbcStatusCode
ConnectionGetInfo(AdbcConnection * conn, const uint32_t * info_codes, size_t info_codes_len, ArrowArrayStream * out, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        return firebolt::adbc::ConnectionGetInfo(
            static_cast<FireboltConnection *>(conn->private_data), info_codes, info_codes_len, out, error);
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionGetObjects(
    AdbcConnection * conn,
    int depth,
    const char * catalog,
    const char * db_schema,
    const char * table_name,
    const char ** table_type,
    const char * column_name,
    ArrowArrayStream * out,
    AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        return firebolt::adbc::ConnectionGetObjects(
            static_cast<FireboltConnection *>(conn->private_data),
            depth,
            catalog,
            db_schema,
            table_name,
            table_type,
            column_name,
            out,
            error);
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionGetTableSchema(
    AdbcConnection * conn, const char * catalog, const char * db_schema, const char * table_name, ArrowSchema * out, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        return firebolt::adbc::ConnectionGetTableSchema(
            static_cast<FireboltConnection *>(conn->private_data), catalog, db_schema, table_name, out, error);
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionGetTableTypes(AdbcConnection * conn, ArrowArrayStream * out, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        return firebolt::adbc::ConnectionGetTableTypes(static_cast<FireboltConnection *>(conn->private_data), out, error);
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionReadPartition(
    AdbcConnection * /*conn*/,
    const uint8_t * /*serialized_partition*/,
    size_t /*serialized_length*/,
    ArrowArrayStream * /*out*/,
    AdbcError * error)
{
    return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "ConnectionReadPartition not implemented");
}

static AdbcStatusCode ConnectionCommit(AdbcConnection * conn, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        auto * fc = static_cast<FireboltConnection *>(conn->private_data);
        if (fc->autocommit)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Cannot commit: connection is in autocommit mode");
        if (!fc->in_transaction)
            return ADBC_STATUS_OK; // nothing to commit
        AdbcStatusCode rc = RunSimpleSql(fc, "COMMIT", error);
        if (rc == ADBC_STATUS_OK)
            fc->in_transaction = false;
        return rc;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode ConnectionRollback(AdbcConnection * conn, AdbcError * error)
{
    try
    {
        if (!conn || !conn->private_data)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
        auto * fc = static_cast<FireboltConnection *>(conn->private_data);
        if (fc->autocommit)
            return SetError(error, ADBC_STATUS_INVALID_STATE, "Cannot rollback: connection is in autocommit mode");
        if (!fc->in_transaction)
            return ADBC_STATUS_OK; // nothing to roll back
        AdbcStatusCode rc = RunSimpleSql(fc, "ROLLBACK", error);
        if (rc == ADBC_STATUS_OK)
            fc->in_transaction = false;
        return rc;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

// ============================================================
// Statement
// ============================================================

static AdbcStatusCode StatementNew(AdbcConnection * conn, AdbcStatement * stmt, AdbcError * error)
{
    if (!conn || !conn->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    if (!stmt)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "AdbcStatement is null");
    try
    {
        auto * fs = new FireboltStatement();
        fs->conn = static_cast<FireboltConnection *>(conn->private_data);
        stmt->private_data = fs;
        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode StatementRelease(AdbcStatement * stmt, AdbcError * /*error*/)
{
    if (!stmt || !stmt->private_data)
        return ADBC_STATUS_OK;
    delete static_cast<FireboltStatement *>(stmt->private_data);
    stmt->private_data = nullptr;
    return ADBC_STATUS_OK;
}

static AdbcStatusCode StatementSetSqlQuery(AdbcStatement * stmt, const char * query, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    if (!query)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Query is null");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);
    fs->sql = query;
    // Bound payload is tied to the previous SQL and must be dropped when the
    // statement text changes.
    fs->bound.reset();
    return ADBC_STATUS_OK;
}

static AdbcStatusCode StatementSetSubstraitPlan(AdbcStatement * /*stmt*/, const uint8_t * /*plan*/, size_t /*length*/, AdbcError * error)
{
    return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "Substrait plans not supported");
}

// Issues no request: Firebolt has no server-side prepare, a parameterised statement
// being sent whole every time with `$N` resolved from the `query_parameters` setting.
// ADBC allows this — Prepare is optional on the way to execution, promises only that
// the statement is reusable, and leaves parameter metadata to GetParameterSchema.  A
// round-trip here would double the request count of every `cursor.execute()`, which
// calls Prepare whenever the query text changes.
//
// Returns OK rather than NOT_IMPLEMENTED because the statement is in fact reusable
// with new parameters, which is what Prepare promises.
static AdbcStatusCode StatementPrepare(AdbcStatement * stmt, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    return ADBC_STATUS_OK;
}

// Snapshot the bound stream's schema into fs->ingest->schema (deep copy).
// Caller must have already populated fs->ingest.  The schema is needed after
// Bind/BindStream returns so that ExecuteQuery can build CREATE TABLE /
// INSERT statements with column names and types.
static AdbcStatusCode CaptureBoundSchema(FireboltStatement * fs, const ArrowSchema * schema, AdbcError * error)
{
    fs->bound->schema.reset();
    if (!schema || !schema->release)
        return ADBC_STATUS_OK;
    if (ArrowSchemaDeepCopy(schema, fs->bound->schema.get()) != 0)
        return SetError(error, ADBC_STATUS_INTERNAL, "ArrowSchemaDeepCopy failed");
    return ADBC_STATUS_OK;
}

// Both Bind entry points take ownership of what they are handed; whatever is not
// retained is released here.
static AdbcStatusCode StatementBind(AdbcStatement * stmt, ArrowArray * values, ArrowSchema * schema, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);

    auto & bound = fs->initAndGetBoundData();
    bound.batches.clear();
    bound.data_bound = false;

    // The statement keeps a deep copy of the schema, so the caller's goes either way;
    // the array is moved in.
    AdbcStatusCode capture_rc = CaptureBoundSchema(fs, schema, error);
    if (schema && schema->release)
        schema->release(schema);
    if (capture_rc != ADBC_STATUS_OK)
    {
        if (values && values->release)
            values->release(values);
        return capture_rc;
    }

    if (values && values->release)
    {
        nanoarrow::UniqueArray batch;
        ArrowArrayMove(values, batch.get());
        bound.batches.push_back(std::move(batch));
        bound.data_bound = true;
    }

    return ADBC_STATUS_OK;
}

static AdbcStatusCode StatementBindStream(AdbcStatement * stmt, ArrowArrayStream * stream, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);

    auto & bound = fs->initAndGetBoundData();
    bound.batches.clear();
    bound.data_bound = false;

    // The driver owns the stream from here on, including on every failure path.
    nanoarrow::UniqueArrayStream owned_stream;
    if (stream && stream->release)
        ArrowArrayStreamMove(stream, owned_stream.get());

    // Capture the stream schema (deep-copied) before draining the stream.
    bound.schema.reset();
    if (owned_stream->release && owned_stream->get_schema)
    {
        ArrowSchema schema{};
        if (owned_stream->get_schema(owned_stream.get(), &schema) == 0)
        {
            AdbcStatusCode capture_rc = CaptureBoundSchema(fs, &schema, error);
            if (schema.release)
                schema.release(&schema);
            if (capture_rc != ADBC_STATUS_OK)
                return capture_rc;
        }
    }

    // Drained now, not at execution: a stream is single-pass, and the caller may
    // release its side once Bind returns.
    while (owned_stream->release && owned_stream->get_next)
    {
        nanoarrow::UniqueArray batch;
        if (owned_stream->get_next(owned_stream.get(), batch.get()) != 0)
        {
            const char * message = owned_stream->get_last_error ? owned_stream->get_last_error(owned_stream.get()) : nullptr;
            bound.batches.clear();
            return SetError(
                error, ADBC_STATUS_INVALID_ARGUMENT, std::string("Cannot read the bound data: ") + (message ? message : "unknown error"));
        }
        if (!batch->release)
            break;
        bound.batches.push_back(std::move(batch));
    }
    // A stream that yielded nothing is still bound data (a zero-row create ingest
    // uploads a schema-only payload and makes an empty table).  No stream is not.
    bound.data_bound = owned_stream->release != nullptr;

    return ADBC_STATUS_OK;
}

// ============================================================
// Query parameters
// ============================================================

// Render the bound Arrow data as one `query_parameters` setting value per row — one
// parameter set, and so one execution, each.  Reads the retained ArrowArrays
// directly: none of this leaves as Arrow IPC, so none of it is encoded as Arrow IPC.
static AdbcStatusCode BuildParameterSets(const BoundData & bound, bool bind_by_name, std::vector<std::string> & out, AdbcError * error)
{
    out.clear();

    const ArrowSchema * schema = bound.schema.get();
    if (!schema->release || !schema->format || strcmp(schema->format, "+s") != 0)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Bound parameters must be a record batch");

    for (const nanoarrow::UniqueArray & batch : bound.batches)
    {
        ArrowArrayView view{};
        memset(&view, 0, sizeof(view));
        FIREBOLT_SCOPE_GUARD(ArrowArrayViewReset(&view));

        ArrowError arrow_error{};
        if (ArrowArrayViewInitFromSchema(&view, schema, &arrow_error) != 0)
            return SetError(
                error, ADBC_STATUS_INVALID_ARGUMENT, std::string("Bound parameter schema is unsupported: ") + arrow_error.message);
        if (ArrowArrayViewSetArray(&view, batch.get(), &arrow_error) != 0)
            return SetError(
                error, ADBC_STATUS_INVALID_ARGUMENT, std::string("Bound parameter data is unsupported: ") + arrow_error.message);

        for (int64_t row = 0; row < batch->length; ++row)
        {
            std::string json;
            std::string message;
            AdbcStatusCode rc = buildQueryParametersJson(schema, &view, row, bind_by_name, json, message);
            if (rc != ADBC_STATUS_OK)
                return SetError(error, rc, message);
            out.push_back(std::move(json));
        }
    }

    return ADBC_STATUS_OK;
}

// ============================================================
// Parameter metadata (execution_mode=describe_parameters)
// ============================================================

// Pull the single string cell out of an Arrow response.
static AdbcStatusCode ReadSingleStringPayload(std::vector<uint8_t> body, const std::string & context, std::string & out, AdbcError * error)
{
    nanoarrow::UniqueArrayStream stream;
    if (Status status = ExportIpcBytesAsArrowStream(std::move(body), stream.get()); !status.ok())
        return SetError(error, status.code, "Cannot read the " + context + " response: " + status.message);

    nanoarrow::UniqueSchema schema;
    if (stream->get_schema(stream.get(), schema.get()) != 0 || schema->n_children != 1)
        return SetError(error, ADBC_STATUS_INTERNAL, "Unexpected " + context + " response shape");

    nanoarrow::UniqueArray batch;
    if (stream->get_next(stream.get(), batch.get()) != 0 || !batch->release || batch->length < 1)
        return SetError(error, ADBC_STATUS_INTERNAL, "Empty " + context + " response");

    ArrowArrayView view{};
    memset(&view, 0, sizeof(view));
    FIREBOLT_SCOPE_GUARD(ArrowArrayViewReset(&view));
    if (ArrowArrayViewInitFromSchema(&view, schema->children[0], nullptr) != 0
        || ArrowArrayViewSetArray(&view, batch->children[0], nullptr) != 0)
        return SetError(error, ADBC_STATUS_INTERNAL, "Unexpected " + context + " response type");
    if (ArrowArrayViewIsNull(&view, 0) || (view.storage_type != NANOARROW_TYPE_STRING && view.storage_type != NANOARROW_TYPE_LARGE_STRING))
        return SetError(error, ADBC_STATUS_INTERNAL, "Unexpected " + context + " response type");

    ArrowStringView s = ArrowArrayViewGetStringUnsafe(&view, 0);
    out.assign(s.data, static_cast<size_t>(s.size_bytes));
    return ADBC_STATUS_OK;
}

// Ask the server to validate the statement and report its parameter types without
// executing it.
//
// Not cached: the types come from the objects the statement names, so DDL from any
// connection changes the answer while the text stays the same, and there is no
// invalidation event the driver can see (dbapi re-issues SetSqlQuery only when the
// text changes).  Asking every time costs one request on a rare explicit call —
// GetParameterSchema is reached only from `cursor.adbc_prepare()`.
static AdbcStatusCode Describe(FireboltStatement * fs, std::string & out_payload, AdbcError * error)
{
    auto * conn = fs->conn;

    std::unordered_map<std::string, std::string> params = conn->session_params;
    // Type inference must not join an open transaction, which would spend a
    // transaction step on a statement the caller never ran.  The server's own
    // PostgreSQL handler excludes it the same way.
    params.erase(TRANSACTION_ID_PARAM);
    params.erase(TRANSACTION_SEQUENCE_PARAM);
    params[EXECUTION_MODE_SETTING] = DESCRIBE_PARAMETERS_MODE;

    auto resp = conn->http->executeQuery(fs->sql, params);
    // Session updates from the probe are not applied: it was never part of the
    // session's transaction.
    if (!resp.isSuccess())
        return HttpRespToStatus(resp, error);

    return ReadSingleStringPayload(std::move(resp.body), "describe", out_payload, error);
}

static AdbcStatusCode StatementGetParameterSchema(AdbcStatement * stmt, ArrowSchema * schema, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    if (!schema)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Output schema is null");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);
    if (!fs->conn || !fs->conn->http)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");
    if (fs->sql.empty())
        return SetError(error, ADBC_STATUS_INVALID_STATE, "No query has been set");

    try
    {
        std::string payload;
        AdbcStatusCode rc = Describe(fs, payload, error);
        if (rc != ADBC_STATUS_OK)
            return rc;

        std::string message;
        rc = buildParameterSchema(payload, schema, message);
        if (rc != ADBC_STATUS_OK)
            return SetError(error, rc, message);
        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode StatementSetOption(AdbcStatement * stmt, const char * key, const char * value, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);
    if (!key)
        return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Option key is null");

    const std::string_view k{key};
    const std::string v(value ? value : "");

    if (k == FIREBOLT_ADBC_STATEMENT_OPTION_BIND_BY_NAME)
    {
        // Adds a name alias per bound column, for statements reading a parameter
        // through `param('name')`.
        if (v == ADBC_OPTION_VALUE_ENABLED)
            fs->bind_by_name = true;
        else if (v == ADBC_OPTION_VALUE_DISABLED)
            fs->bind_by_name = false;
        else
            return SetError(
                error,
                ADBC_STATUS_INVALID_ARGUMENT,
                std::string("Invalid value for ") + FIREBOLT_ADBC_STATEMENT_OPTION_BIND_BY_NAME + ": expected \""
                    + ADBC_OPTION_VALUE_ENABLED + "\" or \"" + ADBC_OPTION_VALUE_DISABLED + "\", got \"" + v + "\"");
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_TARGET_TABLE)
    {
        fs->initAndGetBoundData().target_table = v;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_TARGET_CATALOG)
    {
        auto & ingest = fs->initAndGetBoundData();
        ingest.target_catalog = v;
        ingest.ingest_options_set = true;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_TARGET_DB_SCHEMA)
    {
        auto & ingest = fs->initAndGetBoundData();
        ingest.target_db_schema = v;
        ingest.ingest_options_set = true;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_MODE)
    {
        auto & ingest = fs->initAndGetBoundData();
        if (v == ADBC_INGEST_OPTION_MODE_APPEND)
            ingest.mode = IngestMode::Append;
        else if (v == ADBC_INGEST_OPTION_MODE_CREATE)
            ingest.mode = IngestMode::Create;
        else if (v == ADBC_INGEST_OPTION_MODE_REPLACE)
            ingest.mode = IngestMode::Replace;
        else if (v == ADBC_INGEST_OPTION_MODE_CREATE_APPEND)
            ingest.mode = IngestMode::CreateAppend;
        else
            // A rejected value changes nothing, the flag included.
            return SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "Unknown ingest mode: " + v);
        ingest.ingest_options_set = true;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_TEMPORARY)
    {
        // Firebolt has no notion of session-temporary tables.  Accept the no-op
        // value silently so dbapi callers that pass temporary=False work.  Any
        // other value (including the standard "true") is reported as not
        // implemented so the dbapi cursor's NotSupportedError fallback can
        // engage.
        if (v == ADBC_OPTION_VALUE_DISABLED || v.empty())
            return ADBC_STATUS_OK;
        return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "Temporary ingest tables are not supported");
    }
    return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "Unsupported statement option '" + std::string(k) + "'");
}

static AdbcStatusCode StatementGetOption(AdbcStatement * stmt, const char * key, char * /*value*/, size_t * /*length*/, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    return UnknownOption("statement", key, error);
}

static AdbcStatusCode
StatementGetOptionBytes(AdbcStatement * stmt, const char * key, uint8_t * /*value*/, size_t * /*length*/, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    return UnknownOption("statement", key, error);
}

static AdbcStatusCode StatementGetOptionDouble(AdbcStatement * stmt, const char * key, double * /*value*/, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    return UnknownOption("statement", key, error);
}

static AdbcStatusCode StatementGetOptionInt(AdbcStatement * stmt, const char * key, int64_t * /*value*/, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    return UnknownOption("statement", key, error);
}

static AdbcStatusCode StatementExecuteQuery(AdbcStatement * stmt, ArrowArrayStream * out, int64_t * rows_affected, AdbcError * error)
{
    if (!stmt || !stmt->private_data)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Statement not initialized");
    auto * fs = static_cast<FireboltStatement *>(stmt->private_data);
    auto * conn = fs->conn;
    if (!conn || !conn->http)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "Connection not initialized");

    if (rows_affected)
        *rows_affected = -1;

    // Clear bound state on every exit path so a bound payload is consumed
    // exactly once (including failures/exceptions).
    FIREBOLT_SCOPE_GUARD(if (fs->bound.has_value()) fs->bound.reset());

    try
    {
        // A new execution replaces this statement's previous result (ADBC), so a
        // stream of it still open is abandoned rather than blocking the connection.
        conn->http->abandonResult(fs->result_response_id);

        // Bound data is either a bulk-ingest payload or a set of query parameters,
        // told apart by whether an ingest target table was set.
        const bool has_data = fs->bound && fs->bound->data_bound;
        const bool is_ingest = fs->bound && !fs->bound->target_table.empty();

        // The target table is what routes the payload to the ingest path, so without
        // it the other ingest options mean nothing: a mistyped or forgotten target
        // table would otherwise become N parameterised executions of the caller's raw
        // SQL.  Checked here, not where the options arrive, because ADBC does not
        // order option calls — the mode may legitimately be set first.
        if (fs->bound && !is_ingest && fs->bound->ingest_options_set)
            return SetError(
                error,
                ADBC_STATUS_INVALID_STATE,
                "Ingest options were set without " ADBC_INGEST_OPTION_TARGET_TABLE
                "; set the target table, or unset " ADBC_INGEST_OPTION_MODE " / " ADBC_INGEST_OPTION_TARGET_CATALOG
                " / " ADBC_INGEST_OPTION_TARGET_DB_SCHEMA " to bind the data as query parameters instead");

        // One `query_parameters` value per bound row, one execution each.  Built
        // before anything is sent, so an unrepresentable value cannot leave a
        // transaction open behind it.
        std::vector<std::string> param_sets;
        if (has_data && !is_ingest)
        {
            AdbcStatusCode rc = BuildParameterSets(*fs->bound, fs->bind_by_name, param_sets, error);
            if (rc != ADBC_STATUS_OK)
                return rc;

            if (param_sets.empty())
            {
                // Nothing bound, nothing to execute: one run with no parameters would
                // fail on the first `$N`.
                if (out)
                    return SetError(
                        error, ADBC_STATUS_INVALID_STATE, "No parameter sets were bound; a result-returning execution needs one.");
                if (rows_affected)
                    *rows_affected = 0;
                return ADBC_STATUS_OK;
            }
        }

        // Lazy BEGIN: start a transaction on the first statement when autocommit is off.
        if (!conn->autocommit && !conn->in_transaction)
        {
            AdbcStatusCode rc = RunSimpleSql(conn, "BEGIN", error);
            if (rc != ADBC_STATUS_OK)
                return rc;
            conn->in_transaction = true;
        }

        // Atomicity gate: Replace/Create/CreateAppend run DDL before the multipart
        // INSERT, so with nothing bound Replace would drop the table and leave it
        // empty.  Rejected before any pre-SQL is generated, so DDL never runs
        // without DML.
        if (is_ingest && !has_data)
            return SetError(
                error, ADBC_STATUS_INVALID_STATE, "Ingest target set but no data bound; call Bind/BindStream before ExecuteQuery");

        // Bulk ingest: synthesise CREATE / DROP / INSERT statements based on the
        // configured mode and the deep-copied bound schema.  Regenerated on every
        // call to support statement reuse.  Each pre-SQL entry is sent as a
        // separate HTTP request — Firebolt rejects multiple statements in one body.
        // The generated INSERT goes into a local, leaving the statement's own SQL
        // text untouched so it stays re-executable.
        std::string sql = fs->sql;
        std::vector<std::string> pre_sql;
        nanoarrow::UniqueBuffer ipc_bytes;
        if (is_ingest)
        {
            AdbcStatusCode rc = buildIngestSql(fs, pre_sql, sql, error);
            if (rc != ADBC_STATUS_OK)
                return rc;

            // The upload is the only consumer of Arrow IPC.  Encoded before any
            // pre-SQL runs, for the reason the gate above exists: an encoding failure
            // must not leave a Replace having dropped the target.
            rc = SerializeBoundData(*fs->bound, ipc_bytes, error);
            if (rc != ADBC_STATUS_OK)
                return rc;
        }

        for (const auto & stmt_sql : pre_sql)
        {
            AdbcStatusCode pre_rc = RunIngestPreSql(conn, stmt_sql, fs->bound->mode, error);
            if (pre_rc != ADBC_STATUS_OK)
                return pre_rc;
        }

        HttpResponse resp;
        std::vector<std::vector<uint8_t>> parameter_response_bodies;
        if (is_ingest)
        {
            resp = conn->http->executeInsert(sql, {ipc_bytes->data, static_cast<size_t>(ipc_bytes->size_bytes)}, conn->session_params);
            ApplySessionUpdates(conn, resp);
            if (!resp.isSuccess())
                return IngestHttpRespToStatus(resp, fs->bound->mode, error);
        }
        else if (!param_sets.empty())
        {
            // One request per parameter set — "the query is executed once per row of
            // the bound data", for ExecuteQuery as much as ExecuteUpdate.  A failure
            // stops the run; earlier executions stay applied, which is what a
            // transaction is for.  For ExecuteQuery, retain each response so their
            // record batches can be exposed through one ArrowArrayStream.
            for (const auto & param_set : param_sets)
            {
                // A per-request copy: a caller's own `query_parameters` session
                // parameter is overridden for this request, not mutated.
                std::unordered_map<std::string, std::string> params = conn->session_params;
                params[QUERY_PARAMETERS_SETTING] = param_set;

                resp = conn->http->executeQuery(sql, params);
                ApplySessionUpdates(conn, resp);
                if (!resp.isSuccess())
                    return HttpRespToStatus(resp, error);
                if (out)
                    parameter_response_bodies.push_back(std::move(resp.body));
            }
        }
        else if (out)
        {
            // The result the caller reads is streamed: this returns once the response
            // starts, with its status and session updates known.
            StartedResponse started = conn->http->startQuery(sql, conn->session_params);
            ApplySessionUpdates(conn, started.response);
            if (!started.response.isSuccess())
                return HttpRespToStatus(started.response, error);
            fs->result_response_id = started.body->id();
            Status status = ExportIpcReadBufferAsArrowStream(std::move(started.body), out);
            return status.ok() ? ADBC_STATUS_OK : SetError(error, status.code, status.message);
        }
        else
        {
            resp = conn->http->executeQuery(sql, conn->session_params);
            ApplySessionUpdates(conn, resp);
            if (!resp.isSuccess())
                return HttpRespToStatus(resp, error);
        }

        // Bound state is cleared by FIREBOLT_SCOPE_GUARD at function exit.

        if (out)
        {
            Status status = parameter_response_bodies.empty() ? ExportIpcBytesAsArrowStream(std::move(resp.body), out)
                                                              : ExportIpcResponsesAsArrowStream(std::move(parameter_response_bodies), out);
            if (!status.ok())
                return SetError(error, status.code, status.message);
        }

        return ADBC_STATUS_OK;
    }
    catch (std::exception & ex)
    {
        return SetError(error, ADBC_STATUS_INTERNAL, ex.what());
    }
}

static AdbcStatusCode StatementExecutePartitions(
    AdbcStatement * /*stmt*/, ArrowSchema * /*schema*/, AdbcPartitions * /*partitions*/, int64_t * /*rows_affected*/, AdbcError * error)
{
    return SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "StatementExecutePartitions not implemented");
}

// ============================================================
// Driver init
// ============================================================

static AdbcStatusCode DriverRelease(AdbcDriver * /*driver*/, AdbcError * /*error*/)
{
    return ADBC_STATUS_OK;
}

static AdbcStatusCode PopulateDriver(AdbcDriver * driver, AdbcError * error)
{
    if (!driver)
        return SetError(error, ADBC_STATUS_INVALID_STATE, "AdbcDriver is null");

    driver->release = DriverRelease;

    driver->DatabaseNew = DatabaseNew;
    driver->DatabaseGetOption = DatabaseGetOption;
    driver->DatabaseGetOptionBytes = DatabaseGetOptionBytes;
    driver->DatabaseGetOptionDouble = DatabaseGetOptionDouble;
    driver->DatabaseGetOptionInt = DatabaseGetOptionInt;
    driver->DatabaseSetOption = DatabaseSetOption;
    driver->DatabaseInit = DatabaseInit;
    driver->DatabaseRelease = DatabaseRelease;

    driver->ConnectionNew = ConnectionNew;
    driver->ConnectionGetOption = ConnectionGetOption;
    driver->ConnectionGetOptionBytes = ConnectionGetOptionBytes;
    driver->ConnectionGetOptionDouble = ConnectionGetOptionDouble;
    driver->ConnectionGetOptionInt = ConnectionGetOptionInt;
    driver->ConnectionSetOption = ConnectionSetOption;
    driver->ConnectionInit = ConnectionInit;
    driver->ConnectionRelease = ConnectionRelease;
    driver->ConnectionGetInfo = ConnectionGetInfo;
    driver->ConnectionGetObjects = ConnectionGetObjects;
    driver->ConnectionGetTableSchema = ConnectionGetTableSchema;
    driver->ConnectionGetTableTypes = ConnectionGetTableTypes;
    driver->ConnectionReadPartition = ConnectionReadPartition;
    driver->ConnectionCommit = ConnectionCommit;
    driver->ConnectionRollback = ConnectionRollback;

    driver->StatementNew = StatementNew;
    driver->StatementGetOption = StatementGetOption;
    driver->StatementGetOptionBytes = StatementGetOptionBytes;
    driver->StatementGetOptionDouble = StatementGetOptionDouble;
    driver->StatementGetOptionInt = StatementGetOptionInt;
    driver->StatementRelease = StatementRelease;
    driver->StatementExecuteQuery = StatementExecuteQuery;
    driver->StatementPrepare = StatementPrepare;
    driver->StatementSetSqlQuery = StatementSetSqlQuery;
    driver->StatementSetSubstraitPlan = StatementSetSubstraitPlan;
    driver->StatementBind = StatementBind;
    driver->StatementBindStream = StatementBindStream;
    driver->StatementGetParameterSchema = StatementGetParameterSchema;
    driver->StatementSetOption = StatementSetOption;
    driver->StatementExecutePartitions = StatementExecutePartitions;

    return ADBC_STATUS_OK;
}

} // namespace firebolt::adbc

// ============================================================
// Public entry points (C linkage, exported by the platform allowlist)
// ============================================================

#if defined(_WIN32)
#    define FIREBOLT_ADBC_EXPORT __declspec(dllexport)
#else
#    define FIREBOLT_ADBC_EXPORT __attribute__((visibility("default")))
#endif

extern "C" FIREBOLT_ADBC_EXPORT AdbcStatusCode AdbcDriverInit(int version, void * raw_driver, AdbcError * error)
{
    if (version != ADBC_VERSION_1_0_0 && version != ADBC_VERSION_1_1_0)
    {
        if (error)
        {
            error->vendor_code = 0;
            error->message = firebolt::adbc::duplicateString("Unsupported ADBC version");
            error->release = [](AdbcError * e) {
                free(e->message);
                e->message = nullptr;
                e->release = nullptr;
            };
        }
        return ADBC_STATUS_NOT_IMPLEMENTED;
    }
    return firebolt::adbc::PopulateDriver(static_cast<AdbcDriver *>(raw_driver), error);
}

// The driver-specific entry point a driver manager derives from the driver name
// ("firebolt" -> AdbcDriverFireboltInit), so several drivers can share a process.
extern "C" FIREBOLT_ADBC_EXPORT AdbcStatusCode AdbcDriverFireboltInit(int version, void * raw_driver, AdbcError * error)
{
    return AdbcDriverInit(version, raw_driver, error);
}
