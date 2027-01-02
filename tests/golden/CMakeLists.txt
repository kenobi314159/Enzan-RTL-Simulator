# SPDX-License-Identifier: GPL-3.0-or-later
#
# Self-checking HDL cases.
#
# Self-checking is strongly preferred over golden output files: a testbench that calls
# `$fatal` on mismatch needs no golden file to drift out of date. Every case here ends by
# printing `PASS <name>` and calling `$finish`, so a case that stops early — because a
# construct is unsupported, or because the kernel aborted — fails on the missing line rather
# than passing quietly.

# ---------------------------------------------------------------------------
# enzan_add_golden_test(<name> [NO_DIFFERENTIAL] [OWN_TIME_SCALES] [EXTRA_TOPS <module>...])
# ---------------------------------------------------------------------------
#
# Registers `golden.<name>`, which runs sv/<name>.sv and requires the PASS line, and
# `golden.<name>.differential`, which compares the transcript against a reference simulator.
#
# NO_DIFFERENTIAL marks a case where simulators legitimately differ, as two correct ones may in
# delta-level ordering. Such a case still runs under Enzan; it simply is not held to another tool's
# behaviour.
#
# A case runs in nanoseconds, `--timescale ns`, unless OWN_TIME_SCALES says that every module
# states its own time scale, when it runs in the unit the design asks for.
#
# EXTRA_TOPS names top levels beside `tb`, which Icarus Verilog finds for itself.
#
# The options a case runs with are left in `enzan_golden_options_<name>`, so that the waveform
# checks below run it as it runs here.

# A failure line, anchored to the start of one.
#
# The word on its own is not enough. A diagnostic quotes the source line it points at, and a
# case that deliberately writes an out-of-range select has a `$display("FAIL: ...")` on the
# very line being quoted — so the transcript contains the word without anything having failed.
# A real failure is printed by the design and starts its line; a quoted one is indented behind
# a line-number gutter.
set(ENZAN_GOLDEN_FAILURE_PATTERN "\nFAIL")

function(enzan_add_golden_test name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "NO_DIFFERENTIAL;OWN_TIME_SCALES;DIR_WITH_MAKE" ""
                        "EXTRA_TOPS")

  if(arg_DIR_WITH_MAKE)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/sv/${name}")
  else()
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/sv/${name}.sv")
  endif()

  if(NOT EXISTS "${source}")
    message(FATAL_ERROR "golden test '${name}' has no source at ${source}")
  endif()

  set(unit --timescale ns)
  if(arg_OWN_TIME_SCALES)
    set(unit)
  endif()
  foreach(top IN LISTS arg_EXTRA_TOPS)
    list(APPEND unit --top ${top})
  endforeach()
  string(JOIN " " unit_string ${unit})
  set(enzan_golden_options_${name} "${unit}" PARENT_SCOPE)

  if(arg_DIR_WITH_MAKE)
    # Its libraries go into the build tree, cleaned first: beside the sources they would be left
    # in the working tree, shared between builds, and taken as up to date by a newer Enzan.
    add_test(NAME golden.${name}
             COMMAND sh -c "make \"$@\" clean && make \"$@\"" make -C "${source}"
                     "LIB_DIR=${CMAKE_CURRENT_BINARY_DIR}/${name}/rtl_libs"
                     "SYNTH_ARGS=${unit_string}" "ENZAN=$<TARGET_FILE:enzan>")
  else()
    add_test(NAME golden.${name} COMMAND enzan --top tb ${unit} "${source}")
  endif()
  set_tests_properties(
    golden.${name}
    PROPERTIES PASS_REGULAR_EXPRESSION "PASS ${name}"
               FAIL_REGULAR_EXPRESSION "${ENZAN_GOLDEN_FAILURE_PATTERN}"
               TIMEOUT 60)

  if(arg_NO_DIFFERENTIAL OR NOT ENZAN_REFERENCE_SIMULATOR)
    return()
  endif()

  add_test(
    NAME golden.${name}.differential
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-differential.sh" $<TARGET_FILE:enzan>
            "${ENZAN_REFERENCE_SIMULATOR}" "${source}" tb ${unit})
  set_tests_properties(golden.${name}.differential PROPERTIES TIMEOUT 120)
endfunction()

# Differential testing is the single highest-value testing strategy available and must exist
# from M1. It is skipped rather than failed when no reference is installed, so that a
# contributor without one can still run the suite; CI installs one.
find_program(ENZAN_REFERENCE_SIMULATOR iverilog)
if(ENZAN_REFERENCE_SIMULATOR)
  message(STATUS "Differential tests will compare against ${ENZAN_REFERENCE_SIMULATOR}")
else()
  message(STATUS "iverilog not found; differential tests are skipped")
endif()

enzan_add_golden_test(counter)
enzan_add_golden_test(fifo)

enzan_add_golden_test(operators)
enzan_add_golden_test(mixed_signs)
enzan_add_golden_test(port_slices)

# Streaming concatenations, as expressions and as targets. Icarus Verilog has none, and Verilator
# 5.020 neither streams an unpacked array nor left-justifies a stream in a wider target, so the
# case is held to slang's folding of the same rules instead.
enzan_add_golden_test(streaming NO_DIFFERENTIAL)

# Concurrent assertions. Icarus Verilog has none; Verilator 5.020 agrees on every one without a
# `##` or a repetition, which it does not take, but runs the action blocks before the slot's
# non-blocking assignments, where IEEE 1800 section 4.4.2.6 has them in the Reactive region.
enzan_add_golden_test(concurrent_assertions NO_DIFFERENTIAL)
enzan_add_golden_test(control_flow)

# Time zero is where two correct simulators differ most: Icarus Verilog does not evaluate
# `always_comb` there, where IEEE 1800 says it must.
enzan_add_golden_test(scheduling NO_DIFFERENTIAL)

# Depth, repetition and length, which the cases above deliberately do without: three levels of
# hierarchy below the testbench, two modules instantiated three times over at different
# parameters, and several thousand cycles of transfers with faults injected part way through.
# A short case cannot say whether a design's accounting stays straight over a long run, and a
# single-instance case cannot tell a parameter that is honoured from one that is ignored.
enzan_add_golden_test(router)

# Drivers of disjoint bits of one signal, the case drivers of bit ranges exist for: a
# parameterised number of instances whose outputs are bits and slices of one array.
enzan_add_golden_test(drivers)

# What each kind of net holds where nothing drives it.
enzan_add_golden_test(nets)

# Nets with several drivers, resolved per bit: tristate buses, wired logic, pulls and supplies.
enzan_add_golden_test(resolution)

# Drive strengths as two classes: weak drivers yielding to strong ones, as AMD's `glbl` drives its
# reset and its PLLs' lock.
enzan_add_golden_test(strengths)

# Built-in gates over the four values, tristate buffers, an array, a delay and a pad with a pull-up.
enzan_add_golden_test(gates)

# MOS switches over every input and control, and the strength they pass from their input, as
# Altera's I/O buffers drive their outputs.
enzan_add_golden_test(switches)

# User-defined primitives of each kind: combinational over every input, a level-sensitive latch
# and an edge-sensitive flip-flop with an asynchronous clear and an initial state.
enzan_add_golden_test(primitives)

# Named events, triggered and waited on again.
enzan_add_golden_test(named_events)

# `disable` of a named block the statement is in, in a process, a function and a task: a loop's
# body, which goes on with the next iteration, a block holding a loop, and the rest of a block.
enzan_add_golden_test(disable)

# A nonblocking event trigger, which Icarus Verilog does not support, so the case checks itself.
enzan_add_golden_test(nonblocking_events NO_DIFFERENTIAL)

# Separate rise, fall and turn-off delays of a scalar continuous assignment and a gate.
enzan_add_golden_test(rise_fall)

# The same delays on a vector, selected once from the vector's transition. Icarus Verilog does not
# apply the standard's rise choice to a mixed 0-to-1/x/z transition, so this case checks itself.
enzan_add_golden_test(vector_transition_delays NO_DIFFERENTIAL)

# A delay after all drivers of a net resolve, including transition delays, and the distinct delay
# of the continuous assignment written inside a net declaration. Icarus Verilog diagnoses net
# delays as unsupported, so the case checks itself.
enzan_add_golden_test(net_delays NO_DIFFERENTIAL)

# Delayed writes to part of a signal: a memory word at an index known as the design runs, a bit of
# a vector, and a continuous assignment of one bit that rejects a pulse shorter than its delay.
enzan_add_golden_test(delayed_parts)

# Module path delays as Icarus Verilog runs them with `-gspecify`: the most recent input's path,
# the shortest of simultaneous ones, rise and fall delays and those to and from x and z,
# conditions, an edge-sensitive path, a vector and an output an instance inside drives.
enzan_add_golden_test(module_paths)

# `PATHPULSE$ = 0` letting a pulse shorter than its path's delay through, which Icarus Verilog
# ignores, so the case checks itself against IEEE 1800 section 30.7.
enzan_add_golden_test(path_pulses NO_DIFFERENTIAL)

# Two module paths IEEE 1800 refuses that other simulators' models rely on, accepted as warnings:
# a parameter in a path's condition, as Icarus Verilog takes it, and a parallel path from one bit
# to a vector, which Icarus refuses, so that case checks itself.
enzan_add_golden_test(parameter_path_conditions)
enzan_add_golden_test(one_bit_parallel_path NO_DIFFERENTIAL)

# Module paths that differ between the bits of an output, as a carry chain's do: each bit by its
# own paths, at once without one, a parallel path between vectors, and a bit's pulse rejected or
# let through. Icarus Verilog applies a path to a bit to the whole vector, so the case checks
# itself.
enzan_add_golden_test(module_path_bits NO_DIFFERENTIAL OWN_TIME_SCALES)

# Reals as AMD's clock managers compute with them: arithmetic, conversions, the bits of a double,
# the time in fractions of a unit, a clock whose half period is a real variable's, and formatting.
enzan_add_golden_test(reals OWN_TIME_SCALES)

# Every real math system function, with operands held in variables so slang cannot fold the calls.
enzan_add_golden_test(real_math)

# Scalar real input and output ports, directly connected and through an expression. A real keeps
# its encoding through an intermediate connection object rather than becoming a 64-bit vector.
enzan_add_golden_test(real_ports OWN_TIME_SCALES)

# Unpacked arrays of reals, element by element, as Altera's PLL models use them.
enzan_add_golden_test(real_arrays OWN_TIME_SCALES)

# Unpacked arrays and structs of reals as wholes: initialised, copied and compared, each real as a
# real. No free simulator runs these, so the case checks itself against the standard.
enzan_add_golden_test(real_aggregates NO_DIFFERENTIAL OWN_TIME_SCALES)

# Procedural `assign` and `force`: a flip-flop held by its reset, a force over an assign, nets
# released back to their drivers, a variable that keeps its forced value.
enzan_add_golden_test(overrides)

# The same, evaluating their expressions again as what they read changes, which Icarus Verilog
# does only once, so the case checks itself against IEEE 1800 section 10.6.
enzan_add_golden_test(overrides_expressions NO_DIFFERENTIAL)

# The comparisons with don't-care bits: ==?, casez and casex.
enzan_add_golden_test(wildcards)

# `inside` and `case ... inside`, which Icarus Verilog does not implement, so the case checks
# itself against the values IEEE 1800 sections 11.4.13 and 12.5.4 give.
enzan_add_golden_test(inside NO_DIFFERENTIAL)

# Unpacked arrays, stored flat.
enzan_add_golden_test(arrays)

# Assignment patterns with indices for keys, which Icarus Verilog 12 does not implement.
enzan_add_golden_test(pattern_indices NO_DIFFERENTIAL)

# Arrays and structs where Icarus Verilog cannot be the reference: whole-array copy and equality,
# and assignment patterns, which version 12 does not implement; an array through a port, which
# it leaves X; and an index past an inner dimension, which it lets land in the next row where
# IEEE 1800 section 7.4.6 makes it out of range.
enzan_add_golden_test(aggregates NO_DIFFERENTIAL)

# Functions and tasks, inlined into the processes that call them.
enzan_add_golden_test(subroutines)

# The static variables of functions and tasks, which every call shares.
enzan_add_golden_test(static_locals)

# Calls to the functions of another instance, whose static variables are that instance's, as
# Altera's models ask the device-family module they instantiate.
enzan_add_golden_test(instance_functions)

# Callers sharing a static function's scratch variable. Icarus Verilog makes the always_comb
# callers wait on it, and they wake one another without end.
enzan_add_golden_test(static_function_callers NO_DIFFERENTIAL)

# Hierarchical references, down, up and across, from a definition two instances share.
enzan_add_golden_test(hierarchical)

# `%m`, the hierarchical name of the instance it is in, as the standard writes it.
enzan_add_golden_test(scope_names)

# Instances of one parameterisation whose hierarchical references lead to different places.
enzan_add_golden_test(upward_references)

# A second top level that cells reach by name and drive, as AMD's models do `glbl`.
enzan_add_golden_test(glbl EXTRA_TOPS glbl)

# Interfaces, with their own logic, modports, and an interface passed down through a module.
# Icarus Verilog cannot parse an interface with ports or modports, so the case checks itself.
enzan_add_golden_test(interfaces NO_DIFFERENTIAL)

# Arrays of instances, with connections split across the elements.
enzan_add_golden_test(instance_arrays)

# Automatic variables in blocks of static processes, which Icarus Verilog does not implement.
enzan_add_golden_test(automatic NO_DIFFERENTIAL)

# Immediate assertions. Icarus Verilog does not run a cover's action, so the case checks itself.
enzan_add_golden_test(assertions NO_DIFFERENTIAL)

# Event controls on selects, and event lists inside a body.
enzan_add_golden_test(events)

# Intra-assignment delays, and inertial delays on continuous assignments.
enzan_add_golden_test(delays)

# Specify blocks as cell libraries write them: specparams, module paths of no delay, and timing
# checks, which are not run.
enzan_add_golden_test(specify)

# Delays and `$time` in each module's own time unit, rounded to its precision.
enzan_add_golden_test(timescales OWN_TIME_SCALES)

# `wait (condition)`.
enzan_add_golden_test(wait)

# Side effects in operands that `&&`, `||` and `?:` leave unevaluated.
enzan_add_golden_test(short_circuit)

# A type parameter handed down a second level. Icarus Verilog does not parse type parameters.
enzan_add_golden_test(type_parameters NO_DIFFERENTIAL)

# Defparams as Quartus's netlists set parameters: a string longer than the default, which takes
# the type of its value as an override on the instance does, numbers, and one two levels down.
enzan_add_golden_test(defparams)

# Packages, and package variables shared by every module that uses them.
enzan_add_golden_test(packages)

# Loops: `break`, `continue` and `foreach`. Icarus Verilog 12, the version CI installs, has no
# `break` or `continue`; version 13 has both and agrees. A `break` in a `foreach` of two
# dimensions leaves the whole statement, as Verilator does, where Icarus Verilog 13 leaves only
# the inner dimension.
enzan_add_golden_test(loops NO_DIFFERENTIAL)
enzan_add_golden_test(foreach_break NO_DIFFERENTIAL)

# Constructs a parameter makes degenerate, in code a constant condition rules out, accepted with
# a warning. Icarus Verilog accepts most of them but not those in a `?:` arm or a pattern.
enzan_add_golden_test(dead_code NO_DIFFERENTIAL)

# Ports connected to signals wider or narrower than themselves.
enzan_add_golden_test(port_widths)

# Initialized output variables retain their value independently of other drivers.
enzan_add_golden_test(port_initializers)

# Icarus propagates a force on a singly driven net back into its output variable.
enzan_add_golden_test(port_initializers_force NO_DIFFERENTIAL)

# A bus shared through inout ports of the signal's own width, connected as the signal itself.
enzan_add_golden_test(inout)

# Event controls on expressions rather than signals. Icarus Verilog resumes on a change of an
# operand that leaves the value as it was, so the case checks itself.
enzan_add_golden_test(event_expressions NO_DIFFERENTIAL)

# A complex design with many module instances and many levels of hierarchy.
enzan_add_golden_test(large_design_00 DIR_WITH_MAKE NO_DIFFERENTIAL)

# File output, memories loaded from files the design writes first, and a file read a byte at a
# time: compared file by file with what Icarus Verilog does, each in an empty directory, so they
# need it. The script's status is the verdict: a pattern for its success line would also match
# the reference's, which a failing diff prints.
if(ENZAN_REFERENCE_SIMULATOR)
  foreach(name files readmem file_reading)
    add_test(NAME golden.${name}
             COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/run-isolated.sh" $<TARGET_FILE:enzan>
                     "${ENZAN_REFERENCE_SIMULATOR}" "${CMAKE_CURRENT_SOURCE_DIR}/sv/${name}.sv"
                     "${CMAKE_CURRENT_BINARY_DIR}/isolated/${name}")
    set_tests_properties(golden.${name} PROPERTIES
                         FAIL_REGULAR_EXPRESSION "${ENZAN_GOLDEN_FAILURE_PATTERN}")
  endforeach()
endif()

# Random numbers: `$random` against Icarus Verilog, and the seed and random stability.
enzan_add_golden_test(random)
add_test(NAME golden.random_stability
         COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/random_stability.sh" $<TARGET_FILE:enzan>
                 "${CMAKE_CURRENT_SOURCE_DIR}/sv/random_stability.sv"
                 "${CMAKE_CURRENT_BINARY_DIR}/random_stability")
set_tests_properties(golden.random_stability PROPERTIES PASS_REGULAR_EXPRESSION
                                                        "PASS random_stability")

# An error reported while the design runs is the design failing in simulation: status 3.
add_test(NAME golden.runtime_error_status
         COMMAND sh -c "\"$1\" --top tb \"$2\" >/dev/null 2>&1; test $? -eq 3" sh
                 $<TARGET_FILE:enzan> "${CMAKE_CURRENT_SOURCE_DIR}/sv/runtime_error.sv")

# ---------------------------------------------------------------------------
# Waveform output
# ---------------------------------------------------------------------------
#
# A waveform has to open in GTKWave. A viewer needs a display and cannot run in CI, so the
# properties a viewer relies on are checked instead — balanced scopes, declared identifiers,
# widths that match their declaration, reals written as numbers, monotonic time. That is both
# automatable and stricter than "it opened without complaining".
#
# `router` is checked as well as counter and fifo because it is the only one with nested scopes
# and repeated instances, which is where a writer's scope nesting and its aliasing of collapsed
# ports actually get exercised. `reals` and `real_aggregates` hold reals, which a waveform writes
# as numbers, the second beside structs that hold doubles among their bits.
set(ENZAN_GOLDEN_WAVEFORM_CASES counter fifo router reals real_aggregates)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  foreach(case IN LISTS ENZAN_GOLDEN_WAVEFORM_CASES)
    add_test(
      NAME golden.${case}.vcd
      COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-vcd-check.sh" $<TARGET_FILE:enzan>
              "${CMAKE_CURRENT_SOURCE_DIR}/check-vcd.py"
              "${CMAKE_CURRENT_SOURCE_DIR}/sv/${case}.sv" tb ${enzan_golden_options_${case}})
    set_tests_properties(golden.${case}.vcd PROPERTIES TIMEOUT 60)
  endforeach()
else()
  message(STATUS "Python 3 not found; the VCD structure checks are skipped")
endif()

# FST is validated by reading it back with GTKWave's own converter and comparing against the VCD
# written from the same run. That checks the file is readable, that its hierarchy survives
# including the aliases a collapsed port needs, and that the two writers agree about every value —
# which is a far stronger statement than either writer passing a check of its own.
find_program(ENZAN_FST2VCD fst2vcd)
if(Python3_Interpreter_FOUND AND ENZAN_FST2VCD)
  message(STATUS "FST output will be checked against ${ENZAN_FST2VCD}")

  foreach(case IN LISTS ENZAN_GOLDEN_WAVEFORM_CASES)
    add_test(
      NAME golden.${case}.fst
      COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-fst-check.sh" $<TARGET_FILE:enzan>
              "${ENZAN_FST2VCD}" "${CMAKE_CURRENT_SOURCE_DIR}/check-vcd.py"
              "${CMAKE_CURRENT_SOURCE_DIR}/sv/${case}.sv" tb ${enzan_golden_options_${case}})
    set_tests_properties(golden.${case}.fst PROPERTIES TIMEOUT 60)
  endforeach()
else()
  message(STATUS "fst2vcd not found; the FST round-trip checks are skipped")
endif()

# The command line, driven as a Makefile drives it. A library exists so that what one process
# analysed another can run, so the separation is what has to be checked and cannot be checked
# from inside a single invocation.
add_test(NAME golden.library
         COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-library-check.sh" $<TARGET_FILE:enzan>
                 "${CMAKE_CURRENT_SOURCE_DIR}/sv/counter.sv")
set_tests_properties(
  golden.library
  PROPERTIES PASS_REGULAR_EXPRESSION "PASS library"
             FAIL_REGULAR_EXPRESSION "${ENZAN_GOLDEN_FAILURE_PATTERN}"
             TIMEOUT 120)

# A design built with `make`, as docs/libraries.md shows it, actually run. What only `make` can show
# is that the right library rebuilds and no other, which rests on the dependency file naming the
# headers an analysis read — the one thing a build cannot work out for itself.
add_test(NAME golden.make
         COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-make-check.sh" $<TARGET_FILE:enzan>)
set_tests_properties(
  golden.make
  PROPERTIES PASS_REGULAR_EXPRESSION "PASS make"
             FAIL_REGULAR_EXPRESSION "${ENZAN_GOLDEN_FAILURE_PATTERN}"
             TIMEOUT 180)

# cocotb driving Enzan through VPI, as a user runs it, when a Python has cocotb
# (tests/CMakeLists.txt).
if(ENZAN_HAVE_COCOTB)
  add_test(NAME golden.cocotb
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-cocotb-check.sh" $<TARGET_FILE:enzan>
                   "${ENZAN_COCOTB_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/cocotb")
  set_tests_properties(
    golden.cocotb
    PROPERTIES PASS_REGULAR_EXPRESSION "PASS cocotb"
               FAIL_REGULAR_EXPRESSION "FAIL=[1-9]"
               TIMEOUT 300
               ENVIRONMENT_MODIFICATION "${ENZAN_COCOTB_ENVIRONMENT}")

  add_test(
    NAME golden.cocotb.library.verilog
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-cocotb-library-check.sh" $<TARGET_FILE:enzan>
            "${ENZAN_COCOTB_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/cocotb-library-sv" verilog
            include/expected.svh counter.sv)
  add_test(
    NAME golden.cocotb.library.vhdl
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/run-cocotb-library-check.sh" $<TARGET_FILE:enzan>
            "${ENZAN_COCOTB_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/cocotb-library-vhdl" vhdl
            top.vhd counter.vhd)
  set_tests_properties(
    golden.cocotb.library.verilog golden.cocotb.library.vhdl
    PROPERTIES PASS_REGULAR_EXPRESSION "PASS cocotb library"
               FAIL_REGULAR_EXPRESSION "FAIL cocotb library"
               TIMEOUT 300
               ENVIRONMENT_MODIFICATION "${ENZAN_COCOTB_ENVIRONMENT}")
endif()
