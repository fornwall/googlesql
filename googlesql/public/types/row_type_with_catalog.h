//
// Copyright 2019 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#ifndef GOOGLESQL_PUBLIC_TYPES_ROW_TYPE_WITH_CATALOG_H_
#define GOOGLESQL_PUBLIC_TYPES_ROW_TYPE_WITH_CATALOG_H_

namespace googlesql {

// Guarantees that the ROW type's catalog callbacks are installed.
//
// The `:type_with_catalog_impl` build target installs a callback into
// `row_type.cc` from a static initializer, and relies on `alwayslink = 1` to
// keep that translation unit in the link: it exports no strong symbol that
// anything references, so ordinary archive member selection would drop it.
// Bazel honours `alwayslink`, but a build that flattens the dependency
// closure into a plain archive (`cc_static_library`, distro packaging, a
// non-Bazel consumer of a prebuilt `.a`) has nowhere to record the flag, and
// the object is then dropped silently — no link error, and
// `RowOrTableType::HasFieldImpl` reports existing columns as absent instead
// of failing.
//
// Calling this function from any linked code — or anchoring the symbol with
// `-Wl,-u,...` — forces this translation unit into the link, which is
// sufficient: the static initializer in it performs the registration before
// main. The function itself registers nothing (registration is not
// idempotent) and is safe to call any number of times.
void EnsureRowTypeCatalogCallbacksLinked();

}  // namespace googlesql

#endif  // GOOGLESQL_PUBLIC_TYPES_ROW_TYPE_WITH_CATALOG_H_
