-- SPDX-License-Identifier: GPL-3.0-or-later
-- Generics associated slice by slice and element by element, of constrained and unconstrained
-- types, vectors and arrays of records; and two forms the standard refuses, which other simulators
-- run and Enzan warns of: a slice running against the generic's index type, and a signal, whose
-- initial value is what the generic has. GHDL stops at each, so the signals' values were compared
-- with Vivado's simulator.

package shapes is
  type register_info is record
    width : integer;
    writable : boolean;
  end record;
  type register_infos is array (natural range <>) of register_info;
end package;

library ieee;
use ieee.std_logic_1164.all;
use work.shapes.all;

entity holder is
  generic (FIXED : std_logic_vector(7 downto 0) := X"FF";
           OPEN_BITS : std_logic_vector;
           INFOS : register_infos;
           ENABLED : boolean := false;
           COUNT : integer := 1);
  port (fixed_value : out std_logic_vector(7 downto 0);
        open_value : out string(1 to 6);
        open_left, open_right : out integer;
        info_left, info_total : out integer;
        enabled_value : out boolean;
        count_value : out integer);
end entity;

architecture rtl of holder is
begin
  process
    variable total : integer := 0;
  begin
    fixed_value <= FIXED;
    open_value <= to_string(OPEN_BITS);
    open_left <= OPEN_BITS'left;
    open_right <= OPEN_BITS'right;
    info_left <= INFOS'left;
    for index in INFOS'range loop
      if INFOS(index).writable then
        total := total + index * INFOS(index).width;
      end if;
    end loop;
    info_total <= total;
    enabled_value <= ENABLED;
    count_value <= COUNT;
    wait;
  end process;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use work.shapes.all;

entity tb is
end entity;

architecture test of tb is
  constant SPLIT : integer := 4;
  type fixed_values is array (1 to 2) of std_logic_vector(7 downto 0);
  type open_values is array (1 to 2) of string(1 to 6);
  type integers is array (1 to 2) of integer;
  type booleans is array (1 to 2) of boolean;
  signal fixed_value : fixed_values;
  signal open_value : open_values;
  signal open_left, open_right, info_left, info_total, count_value : integers;
  signal enabled_value : booleans;

  -- Each changes at once, which no generic sees; `unset` starts at its type's left value.
  signal enabled : boolean := true;
  signal amount : integer := 5;
  signal unset : boolean;
begin
  pieces : entity work.holder
    generic map (FIXED(SPLIT - 1 downto 0) => X"3", FIXED(7 downto SPLIT) => X"C",
                 OPEN_BITS(0 to 1) => "01", OPEN_BITS(2) => 'Z', OPEN_BITS(3 to 5) => "001",
                 INFOS(1 to 2) => ((8, true), (16, false)), INFOS(3) => (4, true),
                 ENABLED => enabled, COUNT => 2 * amount + 1)
    port map (fixed_value(1), open_value(1), open_left(1), open_right(1), info_left(1),
              info_total(1), enabled_value(1), count_value(1));
  against : entity work.holder
    generic map (OPEN_BITS(5 downto 0) => "110100", INFOS(4 to 4) => (4 => (2, true)),
                 ENABLED => unset)
    port map (fixed_value(2), open_value(2), open_left(2), open_right(2), info_left(2),
              info_total(2), enabled_value(2), count_value(2));
  enabled <= false;
  amount <= 7;
  unset <= true;

  process
  begin
    wait for 1 ns;
    assert fixed_value(1) = X"C3" and fixed_value(2) = X"FF" report "fixed" severity error;
    assert open_value(1) = "01Z001" and open_left(1) = 0 and open_right(1) = 5
      report "open, in pieces" severity error;
    assert open_value(2) = "110100" and open_left(2) = 5 and open_right(2) = 0
      report "open, against its index type" severity error;
    assert info_left(1) = 1 and info_total(1) = 20 report "records" severity error;
    assert info_left(2) = 4 and info_total(2) = 8 report "one record" severity error;
    assert enabled_value(1) and not enabled_value(2) report "a signal" severity error;
    assert count_value(1) = 11 and count_value(2) = 1 report "of a signal" severity error;

    report "PASS generic_actuals";
    std.env.finish;
  end process;
end architecture;
