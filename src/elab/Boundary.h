// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "eir/BitVector.h"
#include "eir/Type.h"

#include <cstdint>
#include <optional>

namespace enzan {
class DiagnosticEngine;
}

namespace enzan::eir {
class Design;
struct ModuleDefinition;
struct Object;
struct BoundaryInitialization;
} // namespace enzan::eir

namespace enzan::elab {

/// Convert an elaborated boundary's source for its initial stand-in value.
eir::BitVector initialBoundaryValue(const eir::BoundaryInitialization& initialization,
                                    eir::ConstBitRef source, eir::Type target);

/// Connects each port whose two sides are of different languages through processes that convert
/// between them (DESIGN_GUIDE.md section 3.5), in the definition instantiating it.
///
/// A port crossing from one language into the other is not joined to its actual as a port of one
/// language is, since the two hold their values differently: a std_ulogic is a byte of code and a
/// SystemVerilog bit is a bit of each plane. Each such connection gets an object of the port's own
/// representation, `<instance>$<port>$boundary`, which the port is joined to, and a conversion each
/// way its mode needs, every one costing exactly one delta cycle: into VHDL by a transaction, as a
/// VHDL signal assignment is, and into SystemVerilog through the non-blocking region, then a
/// continuous assignment, so that a net it drives still resolves. An inout port drives the outer
/// signal with what its own drivers make of it and reads the outer signal back as its effective
/// value, never one side's value as the other's driver, which would hold a value driven once for
/// ever.
///
/// What converts is what the VHDL side's type is made of: std_ulogic codes to four-state bits,
/// `bit` and `boolean` codes to two-state ones, integers as they are, element by element and
/// field by field, the left element and the first field highest on both sides; a scalar real is
/// carried as a double. An unsupported enumeration, physical type, aggregate containing a real,
/// or shape the two sides do not share is refused by name (ENZ3016).
///
/// Runs on the design about to be elaborated, in place, and again on the same design changes
/// nothing: a connection already made through a boundary object is left alone. A library stores
/// what analysis produced, never this. Returns false having reported.
bool bridgeLanguages(eir::Design& design, DiagnosticEngine& diagnostics);

/// How many bits `object`, a VHDL object of `definition`, is in SystemVerilog: what the ports of a
/// module standing for a VHDL entity are as wide as. Nothing when it has a part no conversion
/// covers, which bridging then refuses.
std::optional<std::uint32_t> shownWidth(const eir::ModuleDefinition& definition,
                                        const eir::Object& object);

} // namespace enzan::elab
