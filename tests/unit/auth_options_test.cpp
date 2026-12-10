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

// firebolt.auth_type: one explicit method, each with its own credential keys.
// Driven through the public ADBC entry points.
#include <gtest/gtest.h>

#include "Status.h"
#include "adbc.h"

#include <string>
#include <utility>
#include <vector>

extern "C" AdbcStatusCode AdbcDriverInit(int version, void * raw_driver, AdbcError * error);

namespace
{

using Options = std::vector<std::pair<std::string, std::string>>;

AdbcDriver LoadDriver()
{
    AdbcDriver driver{};
    AdbcError error = ADBC_ERROR_INIT;
    EXPECT_EQ(AdbcDriverInit(ADBC_VERSION_1_1_0, &driver, &error), ADBC_STATUS_OK);
    return driver;
}

firebolt::adbc::Status TakeError(AdbcStatusCode code, AdbcError & error)
{
    firebolt::adbc::Status out{code, error.message ? error.message : ""};
    if (error.release)
        error.release(&error);
    error = ADBC_ERROR_INIT;
    return out;
}

// Set every option, then DatabaseInit.  A bad option is accepted when set and
// reported by Init (see RejectOption in FireboltAdbcDriver.cpp).
firebolt::adbc::Status InitWith(const Options & options)
{
    AdbcDriver driver = LoadDriver();
    AdbcError error = ADBC_ERROR_INIT;
    AdbcDatabase db{};
    EXPECT_EQ(driver.DatabaseNew(&db, &error), ADBC_STATUS_OK);
    for (const auto & [key, value] : options)
        EXPECT_EQ(driver.DatabaseSetOption(&db, key.c_str(), value.c_str(), &error), ADBC_STATUS_OK) << key;
    firebolt::adbc::Status out = TakeError(driver.DatabaseInit(&db, &error), error);
    driver.DatabaseRelease(&db, nullptr);
    return out;
}

void ExpectRejected(const Options & options, AdbcStatusCode code, const std::string & must_mention)
{
    auto result = InitWith(options);
    EXPECT_EQ(result.code, code) << result.message;
    EXPECT_NE(result.message.find(must_mention), std::string::npos) << "message should name '" << must_mention << "': " << result.message;
}

constexpr const char * kUri = "http://localhost:3473";

} // namespace

TEST(AuthTypeTest, DefaultsToNone)
{
    auto result = InitWith({{"uri", kUri}});
    EXPECT_EQ(result.code, ADBC_STATUS_OK) << result.message;
    result = InitWith({{"uri", kUri}, {"firebolt.auth_type", "none"}});
    EXPECT_EQ(result.code, ADBC_STATUS_OK) << result.message;
}

TEST(AuthTypeTest, UnknownValueRejected)
{
    for (const char * value : {"", "basic", "Password", "service-account", "token"})
        ExpectRejected({{"uri", kUri}, {"firebolt.auth_type", value}}, ADBC_STATUS_INVALID_ARGUMENT, "firebolt.auth_type");
}

TEST(AuthTypeTest, MethodIsNeverInferredFromCredentials)
{
    ExpectRejected({{"uri", kUri}, {"username", "alice"}, {"password", "pw"}}, ADBC_STATUS_INVALID_ARGUMENT, "firebolt.auth_type");
    ExpectRejected({{"uri", kUri}, {"firebolt.access_token", "jwt"}}, ADBC_STATUS_INVALID_ARGUMENT, "firebolt.auth_type");
}

TEST(AuthTypeTest, CredentialOfAnotherMethodRejected)
{
    ExpectRejected(
        {{"uri", kUri}, {"firebolt.auth_type", "access_token"}, {"firebolt.access_token", "jwt"}, {"username", "alice"}},
        ADBC_STATUS_INVALID_ARGUMENT,
        "username");
    ExpectRejected(
        {{"uri", kUri}, {"firebolt.auth_type", "password"}, {"username", "alice"}, {"password", "pw"}, {"firebolt.access_token", "jwt"}},
        ADBC_STATUS_INVALID_ARGUMENT,
        "firebolt.access_token");
}

TEST(AuthTypeTest, AccessTokenAccepted)
{
    auto result = InitWith({{"uri", kUri}, {"firebolt.auth_type", "access_token"}, {"firebolt.access_token", "jwt"}});
    EXPECT_EQ(result.code, ADBC_STATUS_OK) << result.message;
}

TEST(AuthTypeTest, AccessTokenRequiresToken)
{
    ExpectRejected({{"uri", kUri}, {"firebolt.auth_type", "access_token"}}, ADBC_STATUS_INVALID_ARGUMENT, "firebolt.access_token");
}

TEST(AuthTypeTest, PasswordRequiresUsernameAndPassword)
{
    ExpectRejected({{"uri", kUri}, {"firebolt.auth_type", "password"}, {"password", "pw"}}, ADBC_STATUS_INVALID_ARGUMENT, "username");
    ExpectRejected({{"uri", kUri}, {"firebolt.auth_type", "password"}, {"username", "alice"}}, ADBC_STATUS_INVALID_ARGUMENT, "password");
}

TEST(AuthTypeTest, PasswordIsNotImplementedYet)
{
    ExpectRejected(
        {{"uri", kUri}, {"firebolt.auth_type", "password"}, {"username", "alice"}, {"password", "pw"}},
        ADBC_STATUS_NOT_IMPLEMENTED,
        "password");
}

TEST(AuthTypeTest, PasswordNeverAppearsInAnError)
{
    auto result = InitWith({{"uri", kUri}, {"username", "alice"}, {"password", "pw_LEAKCHECK"}});
    EXPECT_NE(result.code, ADBC_STATUS_OK);
    EXPECT_EQ(result.message.find("LEAKCHECK"), std::string::npos) << result.message;
}

TEST(AuthTypeTest, ServiceAccountNeedsFb2Account)
{
    ExpectRejected({{"uri", kUri}, {"firebolt.auth_type", "service_account"}}, ADBC_STATUS_INVALID_ARGUMENT, "firebolt.account");
}

TEST(AuthTypeTest, RemovedKeysAreUnknown)
{
    for (const char * key : {"firebolt.token", "firebolt.client_id", "firebolt.client_secret"})
        ExpectRejected({{"uri", kUri}, {key, "x"}}, ADBC_STATUS_NOT_FOUND, key);
}

TEST(AuthTypeTest, MethodAndCredentialsRefusedAfterInit)
{
    AdbcDriver driver = LoadDriver();
    AdbcError error = ADBC_ERROR_INIT;
    AdbcDatabase db{};
    ASSERT_EQ(driver.DatabaseNew(&db, &error), ADBC_STATUS_OK);
    ASSERT_EQ(driver.DatabaseSetOption(&db, "uri", kUri, &error), ADBC_STATUS_OK);
    ASSERT_EQ(driver.DatabaseInit(&db, &error), ADBC_STATUS_OK);
    for (const char * key : {"firebolt.auth_type", "username", "password", "firebolt.access_token"})
    {
        auto result = TakeError(driver.DatabaseSetOption(&db, key, "x", &error), error);
        EXPECT_EQ(result.code, ADBC_STATUS_INVALID_STATE) << key << ": " << result.message;
    }
    driver.DatabaseRelease(&db, nullptr);
}

// ---- Per-connection firebolt.access_token --------------------------------------

namespace
{

struct ConnectionFixture
{
    AdbcDriver driver = LoadDriver();
    AdbcError error = ADBC_ERROR_INIT;
    AdbcDatabase db{};
    AdbcConnection conn{};

    explicit ConnectionFixture(const Options & options)
    {
        EXPECT_EQ(driver.DatabaseNew(&db, &error), ADBC_STATUS_OK);
        EXPECT_EQ(driver.DatabaseSetOption(&db, "uri", kUri, &error), ADBC_STATUS_OK);
        for (const auto & [key, value] : options)
            EXPECT_EQ(driver.DatabaseSetOption(&db, key.c_str(), value.c_str(), &error), ADBC_STATUS_OK) << key;
        EXPECT_EQ(driver.DatabaseInit(&db, &error), ADBC_STATUS_OK) << (error.message ? error.message : "");
        EXPECT_EQ(driver.ConnectionNew(&conn, &error), ADBC_STATUS_OK);
    }

    ~ConnectionFixture()
    {
        driver.ConnectionRelease(&conn, nullptr);
        driver.DatabaseRelease(&db, nullptr);
        if (error.release)
            error.release(&error);
    }

    ConnectionFixture(const ConnectionFixture &) = delete;
    ConnectionFixture & operator=(const ConnectionFixture &) = delete;
};

const Options kAccessTokenDatabase = {{"firebolt.auth_type", "access_token"}, {"firebolt.access_token", "db_jwt"}};

} // namespace

TEST(ConnectionAccessTokenTest, AcceptedWhenDatabaseUsesAccessToken)
{
    ConnectionFixture before_init(kAccessTokenDatabase);
    EXPECT_EQ(
        before_init.driver.ConnectionSetOption(&before_init.conn, "firebolt.access_token", "jwt", &before_init.error), ADBC_STATUS_OK);
    EXPECT_EQ(before_init.driver.ConnectionInit(&before_init.conn, &before_init.db, &before_init.error), ADBC_STATUS_OK);

    ConnectionFixture after_init(kAccessTokenDatabase);
    ASSERT_EQ(after_init.driver.ConnectionInit(&after_init.conn, &after_init.db, &after_init.error), ADBC_STATUS_OK);
    EXPECT_EQ(after_init.driver.ConnectionSetOption(&after_init.conn, "firebolt.access_token", "jwt", &after_init.error), ADBC_STATUS_OK);
}

TEST(ConnectionAccessTokenTest, RejectedAfterInitWhenDatabaseUsesAnotherMethod)
{
    ConnectionFixture fixture({});
    ASSERT_EQ(fixture.driver.ConnectionInit(&fixture.conn, &fixture.db, &fixture.error), ADBC_STATUS_OK);
    auto result
        = TakeError(fixture.driver.ConnectionSetOption(&fixture.conn, "firebolt.access_token", "jwt", &fixture.error), fixture.error);
    EXPECT_EQ(result.code, ADBC_STATUS_INVALID_ARGUMENT) << result.message;
    EXPECT_NE(result.message.find("firebolt.auth_type"), std::string::npos) << result.message;
}

TEST(ConnectionAccessTokenTest, RejectedAtInitWhenDatabaseUsesAnotherMethod)
{
    ConnectionFixture fixture({});
    ASSERT_EQ(fixture.driver.ConnectionSetOption(&fixture.conn, "firebolt.access_token", "jwt", &fixture.error), ADBC_STATUS_OK);
    auto result = TakeError(fixture.driver.ConnectionInit(&fixture.conn, &fixture.db, &fixture.error), fixture.error);
    EXPECT_EQ(result.code, ADBC_STATUS_INVALID_ARGUMENT) << result.message;
    EXPECT_NE(result.message.find("firebolt.auth_type"), std::string::npos) << result.message;
}

TEST(ConnectionAccessTokenTest, OldKeyIsUnsupported)
{
    ConnectionFixture fixture(kAccessTokenDatabase);
    ASSERT_EQ(fixture.driver.ConnectionInit(&fixture.conn, &fixture.db, &fixture.error), ADBC_STATUS_OK);
    auto result = TakeError(fixture.driver.ConnectionSetOption(&fixture.conn, "firebolt.token", "jwt", &fixture.error), fixture.error);
    EXPECT_EQ(result.code, ADBC_STATUS_NOT_IMPLEMENTED) << result.message;
}
