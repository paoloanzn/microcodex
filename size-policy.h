// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Large control paths have many identical sequences for string lifetimes,
// error propagation and cleanup. Clang's minsize function attribute lets
// the machine outliner share them. Scope it to implementation code, after
// all includes: never apply this policy to dependencies or client code.
#if defined(__clang__) && __has_cpp_attribute(clang::minsize)
#define MICROCODEX_SIZE_BEGIN _Pragma("clang attribute push (__attribute__((minsize)), apply_to = function)")
#define MICROCODEX_SIZE_END _Pragma("clang attribute pop")
#else
#define MICROCODEX_SIZE_BEGIN
#define MICROCODEX_SIZE_END
#endif
