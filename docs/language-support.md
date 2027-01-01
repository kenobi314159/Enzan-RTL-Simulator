# Language support

What Enzan simulates of each language, and what it does not yet. Anything it does not support is
reported with its source location and the construct named, and nothing is simulated; a design is
never run with part of it left out.

## SystemVerilog and Verilog

Enzan reads SystemVerilog as IEEE 1800-2017 defines it. **A Verilog source is read as
SystemVerilog**, whatever its extension: Verilog-2005 is almost entirely a subset of SystemVerilog,
so a Verilog design runs unchanged, unless it names something with a word SystemVerilog has made a
keyword, such as `logic`, `bit`, `int` or `final`, which then has to be renamed.

### What works

- Modules, parameters and `defparam`, generate blocks, packages, interfaces and modports, and
  hierarchical references.
- `initial`, `final`, `always`, `always_comb`, `always_ff` and `always_latch`, continuous
  assignments, and tasks and functions.
- Four-state values, packed and unpacked arrays and structs of fixed size, enumerations and reals,
  including powers with real exponents; streaming concatenations, `{<<{...}}` and `{>>{...}}`.
- Nets of every kind with several drivers, resolved by their kind, at strong and weak strengths,
  including declaration delays after resolution; gates, MOS switches and user-defined primitives;
  specify blocks' module path delays.
- Delays, event controls on signals and expressions, named events, `wait`, `force` and `release`,
  `assign` and `deassign`; delayed writes to a whole signal or a selected part.
- Immediate assertions, and concurrent assertions declared in a module: `assert`, `assume` and
  `cover property` of booleans joined by fixed delays (`a ##2 b`) and consecutive repetitions
  (`b[*3]`), with one `|->` or `|=>`, `not` around the property or the consequent, `disable iff`, a
  default clocking block, named properties and sequences, and `$past`, `$rose`, `$fell`, `$stable`, `$changed` and `$sampled`.
- `$display` and its family, files written and read, `$readmemh` and `$readmemb`, `$random`,
  `$urandom` and `$urandom_range`; `$time`, `$stime`, `$realtime`, `$bits`, `$clog2`,
  `$isunknown`, `$countones`, `$onehot`, `$onehot0`, the integer/real conversion functions and all
  real math functions; and `$finish`, `$stop`, `$fatal`, `$error`, `$warning` and `$info`.
- VPI, as cocotb uses it.

### Not yet

- Classes, and what is built on them: UVM, `randomize` and constraints, covergroups.
- `string` variables and ports, ports holding aggregates of reals, dynamic and associative arrays,
  queues and unpacked unions.
- `fork`, a recursive function, `ref` arguments and DPI.
- Concurrent assertions beyond the subset above: a range of delays (`##[1:3]`), goto and
  non-consecutive repetitions, the property operators (`and`, `until`, `s_eventually` and
  the rest), local variables, `restrict`, and a concurrent assertion inside a procedure; deferred
  assertions (`assert #0`, `assert final`).
- An event control whose expression reads a variable local to the process or subprogram, or has a
  side effect.
- A net declaration delay on an `inout` port, or combined with a module path delay.
- A part-select that starts below its vector's lowest bit. With a constant position it is refused;
  with a variable one, as `v[i -: 8]` has where `i` is under 7, it reads X and writes nothing,
  where the bits that are in range should be kept.
- `trireg`, `interconnect`, user-defined nettypes, `highz` strengths, and the resistive and
  bidirectional switches.
- Most system functions beyond those above; any slang computes while analysing works too.

## VHDL

Enzan reads VHDL of IEEE 1076-1993, 2000, 2002, 2008 and 2019, as `--std` says, 2008 by default.

### What works

- Entities and architectures, generics, ports of every mode, components bound by default or by a
  configuration specification, generate statements and blocks.
- Shared variables, of architectures and packages. One whose type is not protected gets a warning
  from VHDL-2000 on, which require a protected one, and works as it does in VHDL-93.
- With a warning, four more things the standard refuses and other simulators run: a choice of a
  case statement, or of an array aggregate with several, that is not locally static but has a value
  once the generics do; a file declared in a pure function; a generic mapped to a signal, which has
  the signal's initial value; and an unconstrained generic mapped by a slice running against its
  index type, `G(7 downto 0) => X"5A"`, which has the slice's bounds. Integer arithmetic that
  overflows before the run wraps with a warning as well.
- Processes and every sequential statement, signal assignments with inertial and transport delay,
  resolved signals with any resolution function, signals of packages among them.
- Enumerations, integers, physical types, reals, a physical value scaled by a real, arrays of any
  number of dimensions and records.
- Functions and procedures, of architectures and packages, recursive ones among them;
  `std_logic_1164`, `numeric_std`, `numeric_bit`, `math_real` and `std.env`.
- `std.textio`, with a line's characters as a string, `l.all`, and files of text and of other
  types, opened with or without a status.
- `'image`, `'path_name` and `'instance_name` in a report, an assertion's message or a `write`;
  `'image`, and functions that return strings made of it, wherever a string may be.
- VHPI, as cocotb uses it.

### Not yet

- Access types beyond `std.textio`'s `line`, and protected types.
- Configuration declarations, external names, and generic packages and subprograms, which VUnit
  and OSVVM are built on.
- Values whose length only the run knows, beyond the strings of a subprogram and slices assigned,
  concatenated for it, written or shown as digits, or given to a reduction operator.
- `/`, `rem` and `mod` of a `numeric_std` vector and an integer that only the run knows; by a
  constant, and of two vectors, they work.
- `'path_name` and `'instance_name` anywhere but a message or a `write`, or of what a package or a
  subprogram declares.

## Both in one design

A design may mix the two languages, either instantiating the other: see
[Mixed-language designs](mixed-language.md) for what crosses between them.
