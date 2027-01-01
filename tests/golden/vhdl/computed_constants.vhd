-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Constants and generics that functions compute before the run: over arrays of arrays, two levels
-- of them unconstrained, their elements and elements of elements; through procedures, aliases, the
-- vector operators and impure functions that turn out to use nothing of the run; with the bounds
-- of ports, generate statements and signals taken from them. As GHDL 4.1 computes them.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;

package tables is
  type rows is array (natural range <>) of std_logic_vector;
  type planes is array (natural range <>) of rows;
  type counts is array (natural range <>) of integer;
  type entry is record
    base : std_logic_vector(7 downto 0);
    sizes : counts(0 to 2);
  end record;
  type entries is array (natural range <>) of entry;

  function sum(v : counts) return integer;
  function mask(bases : rows; width : integer) return std_logic_vector;
  function random_rows(count, width : integer) return rows;
  function flat(p : planes) return std_logic_vector;
  function filled(outer, inner, width : integer) return planes;
  function total(e : entries) return integer;
  function built return entries;
end package;

package body tables is
  function sum(v : counts) return integer is
    variable s : integer := 0;
  begin
    for i in v'low to v'high loop
      s := s + v(i);
    end loop;
    return s;
  end function;

  function mask(bases : rows; width : integer) return std_logic_vector is
    variable m : std_logic_vector(width - 1 downto 0) := (others => '0');
  begin
    for i in 0 to bases'length - 1 loop
      m := m or bases(i);
    end loop;
    return m;
  end function;

  procedure random(s1, s2 : inout positive; low, high : integer; x : out integer) is
    variable r : real;
  begin
    uniform(s1, s2, r);
    if low > high then
      x := low;
      return;
    end if;
    x := integer(r * real(high + 1 - low) - 0.5) + low;
  end procedure;

  procedure put(r : inout rows; at : integer; v : std_logic_vector) is
    alias turned : std_logic_vector(1 to v'length) is v;
  begin
    for i in turned'range loop
      r(at)(v'length - i) := turned(i);
    end loop;
  end procedure;

  function random_rows(count, width : integer) return rows is
    variable v : std_logic_vector(width - 1 downto 0) := (others => '1');
    variable s1 : integer := 8;
    variable s2 : integer := 5;
    variable x : integer := 0;
    variable r : rows(count - 1 downto 0)(width - 1 downto 0);
  begin
    for i in count - 1 downto 0 loop
      random(s1, x => x, high => 2 ** width - 1, low => 0, s2 => s2);
      v := std_logic_vector(unsigned(v) - x);
      put(r, i, v);
    end loop;
    r(0) := (others => '0');
    return r;
  end function;

  function filled(outer, inner, width : integer) return planes is
    variable p : planes(0 to outer - 1)(inner - 1 downto 0)(width - 1 downto 0);
  begin
    for i in p'range loop
      for j in p(i)'range loop
        p(i)(j) := std_logic_vector(to_unsigned(i * 4 + j, width));
        p(i)(j)(width - 1) := '1';
      end loop;
    end loop;
    return p;
  end function;

  function flat(p : planes) return std_logic_vector is
    constant inner : integer := p(0)'length;
    constant width : integer := p(0)(0)'length;
    variable v : std_logic_vector(p'length * inner * width - 1 downto 0);
  begin
    for i in 0 to p'length - 1 loop
      for j in 0 to inner - 1 loop
        v((i * inner + j + 1) * width - 1 downto (i * inner + j) * width) := p(i)(j);
      end loop;
    end loop;
    return v;
  end function;

  function built return entries is
    variable e : entries(1 downto 0);
    alias upper : entry is e(1);
  begin
    e := (others => (base => x"00", sizes => (1, 2, 3)));
    e(0).base(3 downto 0) := x"9";
    e(1).sizes(2) := 30;
    e(1).sizes(0) := -e(1).sizes(1);
    return e;
  end function;

  function total(e : entries) return integer is
    variable s : integer := 0;
  begin
    for i in e'range loop
      s := s + to_integer(unsigned(e(i).base));
      for j in e(i).sizes'range loop
        s := s + e(i).sizes(j);
      end loop;
    end loop;
    return s;
  end function;
end package body;

library ieee;
use ieee.std_logic_1164.all;
use work.tables.all;

entity unit is
  generic (
    count : natural := 3;
    width : natural := 12;
    bases : rows(count - 1 downto 0)(width - 1 downto 0) := random_rows(count, width);
    covered : std_logic_vector(width - 1 downto 0) := mask(bases, width);
    plane : planes(0 to 1)(count - 1 downto 0)(3 downto 0) := filled(2, count, 4);
    list : entries(1 downto 0) := built;
    sizes : counts(count - 1 downto 0) := (others => 0)
  );
end entity;

architecture test of unit is
  impure function doubled(c : counts) return counts is
    variable d : counts(c'high downto c'low) := c;
  begin
    if c'length > 0 then
      for i in c'low to c'high loop
        d(i) := 2 * d(i);
      end loop;
    end if;
    return d;
  end function;

  constant wide : counts(count - 1 downto 0) := doubled(sizes);
  signal s : std_logic_vector(sum(wide) - 1 downto 0) := (others => '0');
  signal t : std_logic_vector(8 * count - 1 downto 0) := flat(plane);
begin
  process
  begin
    report "bases " & to_string(bases(2)) & " " & to_string(bases(1)) & " " & to_string(bases(0));
    report "covered " & to_string(covered) & " s " & integer'image(s'length);
    report "plane " & to_string(plane(1)(2)) & " " & to_string(t);
    report "list " & integer'image(total(list)) & " " & integer'image(list(1).sizes(0));
    wait;
  end process;

  g : for i in 1 to plane(1)(0)'length + wide(0) generate
    process
    begin
      wait for i * ns;
      report "generated " & integer'image(i);
      wait;
    end process;
  end generate;
end architecture;

use work.tables.all;

entity tb is
end entity;

architecture test of tb is
  constant sizes : counts(2 downto 0) := (4, 5, 1);

  -- The element given back is the one chosen at the call, whatever becomes of the index.
  function chosen_at_call return integer is
    variable v : counts(0 to 3) := (others => 0);
    variable i : integer := 1;
    procedure advance(index : inout integer; x : out integer) is
    begin
      index := index + 1;
      x := 5;
    end procedure;
  begin
    advance(i, v(i));
    return 100 * i + 10 * v(1) + v(2);
  end function;
  constant CHOSEN : integer := chosen_at_call;
  constant ODD : integer := (-1) ** 2147483647;
begin
  u : entity work.unit generic map (sizes => sizes);

  process
  begin
    wait for 10 ns;
    report "chosen " & integer'image(CHOSEN) & " " & integer'image(ODD);
    report "PASS computed_constants";
    wait;
  end process;
end architecture;
