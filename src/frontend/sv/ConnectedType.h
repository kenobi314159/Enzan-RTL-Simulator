// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

namespace slang::ast {
class InstanceSymbol;
class Type;
} // namespace slang::ast

namespace enzan::frontend::sv {

/// The type `instance` connects to its port `port`, the port's place among its ports, or null when
/// it connects nothing, or by `.*`, whose names have the port's own type.
///
/// Read from the instance's syntax, without asking for the types of its ports: a port whose type
/// follows what it is connected to is asked for while that type is being found.
const slang::ast::Type* connectedType(const slang::ast::InstanceSymbol& instance, std::size_t port);

/// True when `actual` is not a type a port of the type `formal` takes, but holds as many bits, in
/// packed or unpacked arrays and structures of a fixed size: `logic x [17:0]` for `logic [17:0]`,
/// or `logic [3:0] x [4:0][3:0]` for `logic [15:0] x [4:0]`.
///
/// IEEE 1800 section 23.3.3 has no conversion between the two. Other simulators connect such an
/// array to a port of a VHDL entity bit by bit all the same, the left element first.
bool differsInShapeOnly(const slang::ast::Type& formal, const slang::ast::Type& actual);

} // namespace enzan::frontend::sv
