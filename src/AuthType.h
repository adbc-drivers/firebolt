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

#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <utility>

namespace firebolt::adbc
{

// The "firebolt.auth_type" database option.  It is always explicit, never
// inferred from the credentials, and each method owns its own credential keys, so
// adding a method can never change what an existing configuration means.
enum class AuthType
{
    None, // authentication disabled: no Authorization header
    Password, // `username` / `password`
    ServiceAccount, // firebolt.service_account.* — FB2 SaaS only
    AccessToken, // firebolt.access_token — a bearer token obtained elsewhere
};

inline constexpr std::array<std::pair<AuthType, std::string_view>, 4> kAuthTypeNames = {{
    {AuthType::None, "none"},
    {AuthType::Password, "password"},
    {AuthType::ServiceAccount, "service_account"},
    {AuthType::AccessToken, "access_token"},
}};

inline std::string_view authTypeName(AuthType auth_type)
{
    for (const auto & [type, name] : kAuthTypeNames)
        if (type == auth_type)
            return name;
    return "unknown";
}

inline std::optional<AuthType> parseAuthType(std::string_view name)
{
    for (const auto & [type, type_name] : kAuthTypeNames)
        if (type_name == name)
            return type;
    return std::nullopt;
}

} // namespace firebolt::adbc
