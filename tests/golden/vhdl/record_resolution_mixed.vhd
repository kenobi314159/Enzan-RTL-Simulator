-- SPDX-License-Identifier: GPL-3.0-or-later
-- Different fields use different resolvers, while the tag is unresolved.
library ieee;
use ieee.std_logic_1164.all;
entity tb is end;
architecture test of tb is
  function max_driver(v : integer_vector) return integer is
    variable result : integer := integer'low;
  begin
    for i in v'range loop result := maximum(result, v(i)); end loop;
    return result;
  end;
  function min_driver(v : integer_vector) return integer is
    variable result : integer := integer'high;
  begin
    for i in v'range loop result := minimum(result, v(i)); end loop;
    return result;
  end;
  function fixed_driver(v : integer_vector) return integer is
  begin
    return 42;
  end;
  type item is record
    flag : std_logic;
    hi : max_driver integer;
    lo : min_driver integer;
    tag : bit;
  end record;
  type item_array is array (0 to 1) of item;
  type single_item is record
    flag : std_logic;
    number : fixed_driver integer;
    tag : bit;
  end record;
  type empty_field_record is record
    empty : bit_vector(1 to 0);
    value : std_logic;
  end record;
  signal r : item;
  signal a : item_array;
  signal port_value : item;
  signal channel : item_array;
  signal empty_field : empty_field_record;
  signal single : single_item;
begin
  empty_field <= ("", '0');
  empty_field <= ("", '1');
  single.number <= 5;
  single.tag <= '1';
  source: block
    port (o : out item);
    port map (port_value);
  begin
    o.flag <= 'Z'; o.hi <= 5; o.lo <= 7; o.tag <= '1';
  end block;
  port_value.flag <= '0';
  port_value.hi <= 9;
  port_value.lo <= 2;
  selected_port: block
    port (o : out item);
    port map (channel(0));
  begin
    first: process begin
      o.flag <= '0'; o.hi <= 1; o.lo <= 8; o.tag <= '1';
      wait;
    end process;
    second: process begin
      o.flag <= '1'; o.hi <= 4; o.lo <= 2;
      wait;
    end process;
  end block;
  p1: process begin
    r.flag <= '0'; r.hi <= 1; r.lo <= 8; r.tag <= '1';
    a(0).flag <= '0'; a(0).hi <= 3; a(0).lo <= 9; a(0).tag <= '1';
    a(1).flag <= '1'; a(1).hi <= 2; a(1).lo <= 7; a(1).tag <= '0';
    wait;
  end process;
  p2: process begin
    r.flag <= '1'; r.hi <= 4; r.lo <= 2;
    a(0).flag <= '1'; a(0).hi <= 6; a(0).lo <= 4;
    a(1).flag <= '1'; a(1).hi <= 5; a(1).lo <= 1;
    wait;
  end process;
  process begin
    wait for 1 ns;
    assert r.flag = 'X' and r.hi = 4 and r.lo = 2 and r.tag = '1' severity failure;
    assert a(0).flag = 'X' and a(0).hi = 6 and a(0).lo = 4 and a(0).tag = '1' severity failure;
    assert a(1).flag = '1' and a(1).hi = 5 and a(1).lo = 1 and a(1).tag = '0' severity failure;
    assert port_value.flag = '0' and port_value.hi = 9 and port_value.lo = 2
      and port_value.tag = '1' severity failure;
    assert channel(0).flag = 'X' and channel(0).hi = 4 and channel(0).lo = 2
      and channel(0).tag = '1' severity failure;
    assert empty_field.empty'length = 0 and empty_field.value = 'X' severity failure;
    assert single.number = 42 and single.tag = '1' severity failure;
    report "PASS record_resolution_mixed";
    std.env.finish;
  end process;
end;
