-- SPDX-License-Identifier: GPL-3.0-or-later
-- What the standard refuses and simulators run, which Enzan warns of: choices of case statements
-- and of aggregates with several that only elaboration knows, and a file declared in a pure
-- function. GHDL refuses the choices whatever its options, so the results were compared with
-- Vivado's simulator.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity decoder is
  generic (WIDTH : positive; FIRST : natural);
  port (address : in std_logic_vector(WIDTH - 1 downto 0); picked : out natural);
end entity;

architecture rtl of decoder is
  constant ZERO : std_logic_vector(WIDTH - 1 downto 0) := (others => '0');
  constant BASE : std_logic_vector(WIDTH - 1 downto 0) :=
    std_logic_vector(to_unsigned(FIRST, WIDTH));
  constant TOP : std_logic_vector(WIDTH - 1 downto 0) := (WIDTH - 1 => '1', others => '0');
begin
  process (address)
  begin
    case address is
      when ZERO => picked <= 1;
      when BASE => picked <= 2;
      when TOP => picked <= 3;
      when others => picked <= 0;
    end case;
  end process;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use std.textio.all;

entity tb is
  generic (WIDTH : positive := 4; FIRST : natural := 5);
end entity;

architecture test of tb is
  type phase is (idle, busy, done);
  constant LAST : phase := phase'val(FIRST - 3);

  signal address : std_logic_vector(WIDTH - 1 downto 0) := (others => '0');
  signal picked, wider : natural;
  signal marks : bit_vector(11 downto 0);
  signal pair : bit_vector(1 downto 0) := "10";
  signal state : phase := idle;

  function first_line(name : string) return string is
    file source : text open read_mode is name;
    variable l : line;
    variable word : string(1 to 5);
  begin
    readline(source, l);
    read(l, word);
    return word;
  end function;

  function count(value : integer) return integer is
  begin
    case value is
      when FIRST => return 10;
      when 3 | FIRST + 1 => return 20;
      when others => return 30;
    end case;
  end function;

  -- No `others`: the choices cover the type with the generic's value.
  function named(value : phase) return integer is
  begin
    case value is
      when LAST => return 3;
      when idle to busy => return 1;
    end case;
  end function;
begin
  dut : entity work.decoder
    generic map (WIDTH => WIDTH, FIRST => FIRST)
    port map (address => address, picked => picked);
  -- The same architecture where the choices have other values.
  other : entity work.decoder
    generic map (WIDTH => 3, FIRST => 7)
    port map (address => address(2 downto 0), picked => wider);

  marks <= (4 + WIDTH / 2 - 1 downto 4 => pair, others => '0');

  process
    variable top : bit_vector(WIDTH - 1 downto 0) := (WIDTH - 1 => '1', others => '0');
    file sink : text;
    variable l : line;

    procedure give(value : integer) is
    begin
      address <= std_logic_vector(to_unsigned(value, WIDTH));
      wait for 1 ns;
    end procedure;
  begin
    wait for 1 ns;
    assert picked = 1 and wider = 1 report "zero" severity error;
    give(5);
    assert picked = 2 and wider = 0 report "five" severity error;
    give(8);
    assert picked = 3 and wider = 1 report "eight" severity error;
    give(7);
    assert picked = 0 and wider = 2 report "seven" severity error;
    give(4);
    assert picked = 0 and wider = 3 report "four" severity error;

    assert top = "1000" report "a variable's initial value" severity error;
    assert marks = "000000100000" report "a signal's aggregate" severity error;
    assert count(5) = 10 and count(6) = 20 and count(3) = 20 and count(4) = 30
      report "scalar choices" severity error;
    assert named(busy) = 1 and named(done) = 3 report "without others" severity error;

    for value in phase loop
      state <= value;
      wait for 1 ns;
      case state is
        when idle => assert value = idle report "idle" severity error;
        when LAST => assert value = done report "last" severity error;
        when others => assert value = busy report "busy" severity error;
      end case;
    end loop;

    file_open(sink, "relaxed_rules.txt", write_mode);
    write(l, string'("hello, world"));
    writeline(sink, l);
    file_close(sink);
    assert first_line("relaxed_rules.txt") = "hello" report "file" severity error;

    report "PASS relaxed_rules";
    std.env.finish;
  end process;
end architecture;
