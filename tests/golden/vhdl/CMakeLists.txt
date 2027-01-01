# SPDX-License-Identifier: GPL-3.0-or-later
#
# Self-checking VHDL cases, as ../ has for SystemVerilog.
#
# Every case is a testbench entity `tb` that ends by reporting `PASS <name>` and calling
# `std.env.finish`, so a case that stops early fails on the missing line. Any error fails it too:
# an assertion of severity error is reported and the run goes on, so the line alone would not.

# ---------------------------------------------------------------------------
# enzan_add_vhdl_golden_test(<name> [NO_REFERENCE] [GENERICS <NAME=VALUE>...])
# ---------------------------------------------------------------------------
#
# Registers `golden.vhdl.<name>`, which runs <name>.vhd and requires the PASS line, and
# `golden.vhdl.<name>.differential`, which compares the run against GHDL's. GENERICS sets the
# top's generics, with -G for Enzan and -g for GHDL. NO_REFERENCE leaves the comparison out, for
# what GHDL refuses.
function(enzan_add_vhdl_golden_test name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "NO_REFERENCE" "" "GENERICS")
  set(source "${CMAKE_CURRENT_SOURCE_DIR}/${name}.vhd")
  if(NOT EXISTS "${source}")
    message(FATAL_ERROR "golden test '${name}' has no source at ${source}")
  endif()
  set(generics)
  foreach(generic IN LISTS arg_GENERICS)
    list(APPEND generics "-G${generic}")
  endforeach()

  add_test(NAME golden.vhdl.${name} COMMAND enzan --top tb ${generics} "${source}")
  set_tests_properties(
    golden.vhdl.${name}
    PROPERTIES PASS_REGULAR_EXPRESSION "PASS ${name}"
               FAIL_REGULAR_EXPRESSION ": (error|fatal): "
               TIMEOUT 60)

  if(arg_NO_REFERENCE OR NOT ENZAN_VHDL_REFERENCE_SIMULATOR)
    return()
  endif()
  add_test(
    NAME golden.vhdl.${name}.differential
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-ghdl-differential.sh" $<TARGET_FILE:enzan>
            "${ENZAN_VHDL_REFERENCE_SIMULATOR}" "${CMAKE_CURRENT_SOURCE_DIR}/compare-ghdl.py"
            "${source}" tb ${arg_GENERICS})
  set_tests_properties(golden.vhdl.${name}.differential PROPERTIES TIMEOUT 120)
endfunction()

# GHDL is the reference for VHDL. Skipped rather than failed when it is not installed, as Icarus
# Verilog is for SystemVerilog, so that a contributor without it can still run the suite; CI
# installs it.
find_program(ENZAN_VHDL_REFERENCE_SIMULATOR ghdl)
if(ENZAN_VHDL_REFERENCE_SIMULATOR)
  message(STATUS "VHDL differential tests will compare against ${ENZAN_VHDL_REFERENCE_SIMULATOR}")
else()
  message(STATUS "ghdl not found; VHDL differential tests are skipped")
endif()

# A counter on `bit` and `integer` alone, below a testbench that clocks and resets it.
enzan_add_vhdl_golden_test(counter)

# The top named in another case than its declaration's, as VHDL compares names, and as cocotb's
# COCOTB_TOPLEVEL passes it on.
add_test(NAME golden.vhdl.top_in_another_case
         COMMAND enzan --top TB "${CMAKE_CURRENT_SOURCE_DIR}/counter.vhd")
set_tests_properties(
  golden.vhdl.top_in_another_case
  PROPERTIES PASS_REGULAR_EXPRESSION "PASS counter"
             FAIL_REGULAR_EXPRESSION ": (error|fatal): "
             TIMEOUT 60)

# Sequential statements: loops, case, the arithmetic operators' signs, short-circuit operators,
# waits for time and for conditions, and a clock that stops by reassigning itself.
enzan_add_vhdl_golden_test(statements)

# Assignments and local initialisation must respect scalar subtype bounds.
if(ENZAN_VHDL_REFERENCE_SIMULATOR)
  add_test(NAME golden.vhdl.scalar_bounds.differential
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-scalar-bounds.sh" $<TARGET_FILE:enzan>
                   "${ENZAN_VHDL_REFERENCE_SIMULATOR}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/scalar_bounds.vhd")
endif()

# Division by zero must stop at the operation for integers, reals, physical values and
# numeric_std's vectors.
if(ENZAN_VHDL_REFERENCE_SIMULATOR)
  add_test(NAME golden.vhdl.division_errors.differential
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-division-errors.sh" $<TARGET_FILE:enzan>
                   "${ENZAN_VHDL_REFERENCE_SIMULATOR}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/division_errors.vhd")
endif()

# Arrays of bits and of arrays: aggregates, slices, elements by static and dynamic index, signal
# assignments to parts, concatenation, and the operators on arrays.
enzan_add_vhdl_golden_test(arrays)

# Array-valued choices in aggregates, including directions and signal updates.
enzan_add_vhdl_golden_test(aggregate_slices)

# The predefined edge functions of bit and boolean signals.
enzan_add_vhdl_golden_test(predefined_edges)

# Position attributes on ascending and descending scalar subtypes.
enzan_add_vhdl_golden_test(position_attributes)

# Subprograms, callable and inlined, of a package and of an architecture.
enzan_add_vhdl_golden_test(subprograms)

# A counter on std_logic and numeric_std, which are translated from the IEEE packages' own bodies.
enzan_add_vhdl_golden_test(ieee_counter)

# A FIFO on std_logic and numeric_std.
enzan_add_vhdl_golden_test(fifo)

# Records: as signals, variables and ports, with fields assigned and aggregates of every kind.
enzan_add_vhdl_golden_test(records)

# Record element constraints on objects, arrays of records, and nested records.
enzan_add_vhdl_golden_test(record_constraints)

# Resolved record fields and generated ports with undriven fields.
enzan_add_vhdl_golden_test(record_resolution)
enzan_add_vhdl_golden_test(record_resolution_mixed)

# Generate statements and blocks, flattened into the architecture they are in, and ports
# associated with parts of signals or in parts.
enzan_add_vhdl_golden_test(generate)

# Report messages built from strings a design computes.
enzan_add_vhdl_golden_test(messages)

# 'path_name and 'instance_name, which differ between the instances one translation serves.
enzan_add_vhdl_golden_test(path_names)

# Loops unrolled because a slice in them moves with their parameter.
enzan_add_vhdl_golden_test(unrolled)

# numeric_std's shifts by run-time amounts, which assign slices of run-time lengths.
enzan_add_vhdl_golden_test(shifts)

# numeric_std's and numeric_bit's division, rem and mod by divisors known only at run time.
enzan_add_vhdl_golden_test(vector_division)

# Reals: generics, signals, arithmetic, comparisons and conversions.
enzan_add_vhdl_golden_test(reals)

# std.textio, run natively: lines to output and to a file, and read back.
enzan_add_vhdl_golden_test(textio)

# What write and 'image make of values of each type.
enzan_add_vhdl_golden_test(images)

# Slices bounded by calls, rotations by a count the run gives, recursive functions, and a line's
# characters as a string.
enzan_add_vhdl_golden_test(computed_lengths)

# Functions whose string result has a length only the run knows.
enzan_add_vhdl_golden_test(string_functions)

# Vectors of run-time length written and shown in binary, octal and hexadecimal.
enzan_add_vhdl_golden_test(moving_digits)

# Strings whose lengths only the run knows, held in the kernel's scratch, as a file is parsed.
enzan_add_vhdl_golden_test(strings)

# Resolved signals: std_logic's resolution and a design's own, with several drivers.
enzan_add_vhdl_golden_test(resolution)

# A resolution function an architecture declares.
enzan_add_vhdl_golden_test(local_resolution)

# Resolution functions of composite values, of arrays and of records.
enzan_add_vhdl_golden_test(composite_resolution)

# Drivers of assignments that branches ruled out statically, and a null loop, never run.
enzan_add_vhdl_golden_test(drivers)

# Arrays of an unconstrained array type, as OFM's slv_array_t: objects, subprograms and a generic.
enzan_add_vhdl_golden_test(element_constraints)

# GHDL's run options: the IEEE packages' warnings reported, or not, and the severity that ends a
# run. Each runs the same design and is told apart by what it prints.
set(options_source "${CMAKE_CURRENT_SOURCE_DIR}/options.vhd")
add_test(NAME golden.vhdl.options.ieee_asserts_enabled COMMAND enzan --top tb "${options_source}")
set_tests_properties(golden.vhdl.options.ieee_asserts_enabled
                     PROPERTIES PASS_REGULAR_EXPRESSION "metavalue detected.*PASS options")
add_test(NAME golden.vhdl.options.ieee_asserts_disabled
         COMMAND enzan --top tb --ieee-asserts disable "${options_source}")
set_tests_properties(golden.vhdl.options.ieee_asserts_disabled
                     PROPERTIES PASS_REGULAR_EXPRESSION "converted 0" FAIL_REGULAR_EXPRESSION
                                "metavalue")
add_test(NAME golden.vhdl.options.assert_level_error
         COMMAND enzan --top tb --assert-level error "${options_source}")
set_tests_properties(golden.vhdl.options.assert_level_error
                     PROPERTIES PASS_REGULAR_EXPRESSION "an error" FAIL_REGULAR_EXPRESSION
                                "PASS options")

# A source that cannot be opened is reported as that, whatever its name says it holds, rather than
# as a design of both languages, which a build without SystemVerilog cannot analyse.
add_test(NAME golden.vhdl.missing_source COMMAND enzan --top tb
                                                 "${CMAKE_CURRENT_SOURCE_DIR}/counter.vhd" missing.sv)
set_tests_properties(golden.vhdl.missing_source
                     PROPERTIES PASS_REGULAR_EXPRESSION "cannot open file 'missing.sv'"
                                FAIL_REGULAR_EXPRESSION "both VHDL and SystemVerilog")

# Delays rounded to a coarser unit than VHDL's femtoseconds, the static one with a warning.
add_test(NAME golden.vhdl.coarse_timescale
         COMMAND enzan --timescale ns --top tb "${CMAKE_CURRENT_SOURCE_DIR}/coarse_timescale.vhd")
set_tests_properties(
  golden.vhdl.coarse_timescale
  PROPERTIES PASS_REGULAR_EXPRESSION "is rounded to 8000000 fs.*PASS coarse_timescale"
             FAIL_REGULAR_EXPRESSION ": (error|fatal): ")

# Components bound by configuration specifications.
enzan_add_vhdl_golden_test(configurations)

# Conversion functions in port maps.
enzan_add_vhdl_golden_test(conversions)

# Files of types other than text, written and read back.
enzan_add_vhdl_golden_test(files)

# Waveforms to parts of signals, delayed and inertial.
enzan_add_vhdl_golden_test(parts)

# A wait of no time resumes in the next delta cycle, after the signals update.
enzan_add_vhdl_golden_test(delta)

# Postponed processes, which see only what a time step ends with.
enzan_add_vhdl_golden_test(postponed)

# Out ports' defaults and ports connected by parts and through conversions.
enzan_add_vhdl_golden_test(ports)

# Ports associated with expressions, which follow them a delta cycle later.
enzan_add_vhdl_golden_test(actuals)

# Inout ports associated with parts of a bus and through conversions.
enzan_add_vhdl_golden_test(inout)

# A unit instantiating itself, with ports associated with slices of its own ports.
enzan_add_vhdl_golden_test(recursive_ports)

# The operators of std_logic_1164 and numeric_std on vectors, which Enzan computes natively where
# no element is a metavalue, applied to every pair of a set of operands that has one of each.
enzan_add_vhdl_golden_test(ieee_vectors)

# Arrays of no elements as the fields of a record and as the elements of an array.
enzan_add_vhdl_golden_test(null_components)

# Out and inout ports that nothing drives, which are sources of their actuals all the same.
enzan_add_vhdl_golden_test(sources)

# Blocks with generics and ports.
enzan_add_vhdl_golden_test(blocks)

# Aggregates as the targets of variable and signal assignments.
enzan_add_vhdl_golden_test(aggregates)

# Waits with a timeout and a sensitivity or a condition.
enzan_add_vhdl_golden_test(timeouts)

# Dynamic delays are checked before they are rounded to the run's time unit.
if(ENZAN_VHDL_REFERENCE_SIMULATOR)
  add_test(NAME golden.vhdl.delay_errors.differential
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-delay-errors.sh" $<TARGET_FILE:enzan>
                   "${ENZAN_VHDL_REFERENCE_SIMULATOR}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/delay_errors.vhd")
endif()

# 'active, which a transaction makes true without a change.
enzan_add_vhdl_golden_test(active)

# Signals of null ranges, declared but holding nothing.
enzan_add_vhdl_golden_test(nulls)

# Ports and signals a generic makes null, and what is computed of them.
enzan_add_vhdl_golden_test(null_ports)

# Constants, generics and bounds that functions compute before the run.
enzan_add_vhdl_golden_test(computed_constants)

# Constants of a package that build on each other, each computed once.
enzan_add_vhdl_golden_test(package_constants)

# Ports of unconstrained types, which take their bounds from their actuals.
enzan_add_vhdl_golden_test(unconstrained)

# Aliases of signals and of their parts, types, subprograms and constants.
enzan_add_vhdl_golden_test(aliases)

# Deferred constants, given their values by their package's body.
enzan_add_vhdl_golden_test(deferred)

# Shared variables that are not of a protected type, of architectures, generate statements, blocks
# and packages. GHDL refuses them as VHDL-2008 does unless told to be relaxed.
enzan_add_vhdl_golden_test(shared_variables)
if(ENZAN_VHDL_REFERENCE_SIMULATOR)
  set_tests_properties(golden.vhdl.shared_variables.differential PROPERTIES ENVIRONMENT
                                                                            "GHDL_FLAGS=-frelaxed")
endif()

# Choices only elaboration knows and a file in a pure function, which the standard refuses.
enzan_add_vhdl_golden_test(relaxed_rules NO_REFERENCE)

# Generics associated in slices, one running against its index type, and with signals, which the
# standard refuses; GHDL 4.1 stops at the slices.
enzan_add_vhdl_golden_test(generic_actuals NO_REFERENCE)

# Slices whose length only the run knows.
enzan_add_vhdl_golden_test(moving_slices)

# Signals of packages.
enzan_add_vhdl_golden_test(package_signals)

# Generics of record types, and their fields folded.
enzan_add_vhdl_golden_test(record_generics)

# A testbench's generics set from the command line, one of them having no default.
enzan_add_vhdl_golden_test(top_generics GENERICS width=8 enabled=true name=uart pattern=1010
                           level='1' depth=-3)

# VHDL analysed into libraries and run from them, as a Makefile drives it.
add_test(NAME golden.vhdl.library COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-library-check.sh"
                                          $<TARGET_FILE:enzan>)
set_tests_properties(
  golden.vhdl.library
  PROPERTIES PASS_REGULAR_EXPRESSION "PASS library"
             FAIL_REGULAR_EXPRESSION "FAIL vhdl library"
             TIMEOUT 120)

# cocotb driving a VHDL toplevel through VHPI, as the golden test beside the SystemVerilog
# cases drives one through VPI, when a Python has cocotb.
if(ENZAN_HAVE_COCOTB)
  add_test(NAME golden.cocotb.vhdl
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/../run-cocotb-check.sh" $<TARGET_FILE:enzan>
                   "${ENZAN_COCOTB_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/cocotb" vhdl)
  set_tests_properties(
    golden.cocotb.vhdl
    PROPERTIES PASS_REGULAR_EXPRESSION "PASS cocotb"
               FAIL_REGULAR_EXPRESSION "FAIL=[1-9]"
               TIMEOUT 300
               ENVIRONMENT_MODIFICATION "${ENZAN_COCOTB_ENVIRONMENT}")
endif()
