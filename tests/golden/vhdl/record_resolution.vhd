-- SPDX-License-Identifier: GPL-3.0-or-later
-- Resolution of record fields, including undriven fields of generated output ports.
library ieee;
use ieee.std_logic_1164.all;
package record_resolution_types is
  type logic_pair is record
    x : std_logic;
    y : std_logic_vector(1 downto 0);
  end record;
  type words is array (0 to 1) of std_logic_vector(1 downto 0);
  type bus_record is record
    data : words;
  end record;
end package;

library ieee;
use ieee.std_logic_1164.all;
use work.record_resolution_types.all;
entity partial_source is
  generic (index : natural);
  port (output : out bus_record);
end;
architecture test of partial_source is
begin
  output.data(index) <= "11";
end;

library ieee;
use ieee.std_logic_1164.all;
use work.record_resolution_types.all;
entity tb is end;
architecture test of tb is
  function maximum_driver(values : integer_vector) return integer is
    variable result : integer;
  begin
    for i in values'range loop
      result := maximum(result, values(i));
    end loop;
    return result;
  end;
  type maximum_record is record
    number : maximum_driver integer;
  end record;
  signal value : logic_pair;
  signal connected : bus_record;
  signal number : maximum_record;
begin
  p1: process begin value <= ('0', "0Z"); wait; end process;
  p2: process begin value <= ('1', "10"); wait; end process;
  number <= (number => 7);
  process begin
    number.number <= 1;
    wait for 2 ns;
    number.number <= 100;
    wait;
  end process;
  sources: for i in 0 to 1 generate
    source: entity work.partial_source generic map (i) port map (connected);
  end generate;
  process
    variable samples : integer_vector(1 to 3) := (1, 4, 2);
    variable empty : integer_vector(1 to 0);
  begin
    assert maximum(samples) = 4 and minimum(samples) = 1 severity failure;
    assert maximum(empty) = integer'low and minimum(empty) = integer'high severity failure;
    wait for 1 ns;
    assert value.x = 'X' and value.y = "X0" severity failure;
    assert connected.data(0) = "UU" and connected.data(1) = "UU" severity failure;
    assert number.number = 7 severity failure;
    wait for 2 ns;
    assert number.number = 100 severity failure;
    report "PASS record_resolution";
    std.env.finish;
  end process;
end;
