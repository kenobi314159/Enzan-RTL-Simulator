-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Shared variables of types that are not protected, which VHDL-93 has and later revisions refuse
-- but every simulator runs: what one process assigns, another reads at once, without a delta cycle.

library ieee;
use ieee.std_logic_1164.all;

package tally is
  shared variable total : natural := 5;
  procedure add(amount : natural);
  impure function added(amount : natural) return natural;
  impure function hidden_calls return natural;
end package;

package body tally is
  -- Seen only inside the body.
  shared variable calls : natural;

  procedure add(amount : natural) is
  begin
    total := total + amount;
    calls := calls + 1;
  end procedure;

  impure function added(amount : natural) return natural is
    variable before : natural;
  begin
    before := total;
    for step in 1 to amount loop
      total := total + 1;
    end loop;
    calls := calls + 1;
    assert total = before + amount severity failure;
    return total;
  end function;

  impure function hidden_calls return natural is
    variable result : natural := 0;
  begin
    result := calls;
    return result;
  end function;
end package body;

-- A package that reaches another's variable, which nothing else need refer to.
package behind is
  shared variable seen : integer;
end package;

package front is
  impure function next_seen return integer;
end package;

package body front is
  impure function next_seen return integer is
    variable result : integer;
  begin
    if work.behind.seen = integer'left then
      work.behind.seen := 0;
    end if;
    work.behind.seen := work.behind.seen + 1;
    result := work.behind.seen;
    return result;
  end function;
end package body;

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

-- A memory of two write ports, which is what most of these variables are.
entity dual_port is
  generic (fill : std_logic := '0');
  port (clk_a, clk_b, we_a, we_b : in std_logic;
        addr_a, addr_b : in std_logic_vector(3 downto 0);
        din_a, din_b : in std_logic_vector(7 downto 0);
        dout_a, dout_b : out std_logic_vector(7 downto 0));
end entity;

architecture rtl of dual_port is
  type memory_t is array (0 to 15) of std_logic_vector(7 downto 0);
  shared variable memory : memory_t := (others => (others => fill));
begin
  process (clk_a)
  begin
    if rising_edge(clk_a) then
      if we_a = '1' then
        memory(to_integer(unsigned(addr_a))) := din_a;
      end if;
      dout_a <= memory(to_integer(unsigned(addr_a)));
    end if;
  end process;

  process (clk_b)
  begin
    if rising_edge(clk_b) then
      if we_b = '1' then
        for nibble in 0 to 1 loop
          memory(to_integer(unsigned(addr_b)))(nibble * 4 + 3 downto nibble * 4) :=
            din_b(nibble * 4 + 3 downto nibble * 4);
        end loop;
      end if;
      dout_b <= memory(to_integer(unsigned(addr_b)));
    end if;
  end process;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use std.textio.all;
use work.tally.all;

entity tb is
end entity;

architecture test of tb is
  type pair_t is record
    count : integer;
    bits : std_logic_vector(7 downto 0);
  end record;
  type pairs_t is array (natural range <>) of pair_t;
  type colour_t is (red, green, blue);
  type table_t is array (0 to 1, 0 to 2) of integer;

  shared variable pair : pair_t := (count => 3, bits => x"5A");
  shared variable pairs : pairs_t(1 to 3) := (others => (count => 0, bits => (others => '0')));
  shared variable colour : colour_t;
  shared variable grid : table_t := (others => (others => 0));
  shared variable vector : bit_vector(7 downto 0);
  shared variable nothing : bit_vector(0 downto 1);
  shared variable ratio : real := 0.5;
  shared variable text : line;
  shared variable name : string(1 to 4) := "none";
  shared variable small : integer range 0 to 9 := 4;
  shared variable low, high : bit_vector(3 downto 0);

  alias upper : bit_vector(3 downto 0) is vector(7 downto 4);

  type counts_t is array (0 to 1) of natural;
  signal seen : counts_t := (0, 0);

  signal clk_a, clk_b, we_a, we_b : std_logic := '0';
  signal addr : std_logic_vector(3 downto 0) := x"3";
  signal din : std_logic_vector(7 downto 0) := x"00";
  signal dout_a, dout_b, other_a, other_b : std_logic_vector(7 downto 0);

  procedure bump(variable value : inout integer; variable old : out integer) is
  begin
    old := value;
    value := value + 1;
  end procedure;

  procedure set_all(variable value : inout pairs_t; constant count : in integer) is
  begin
    for index in value'range loop
      value(index).count := count + index;
    end loop;
  end procedure;

  impure function colour_after return colour_t is
    variable result : colour_t;
  begin
    if colour = blue then
      colour := red;
    else
      colour := colour_t'succ(colour);
    end if;
    result := colour;
    return result;
  end function;
begin
  memory : entity work.dual_port
    port map (clk_a, clk_b, we_a, we_b, addr, addr, din, din, dout_a, dout_b);
  -- Another instance has a variable of its own.
  other : entity work.dual_port
    generic map (fill => '1')
    port map (clk_a, clk_b, '0', '0', addr, addr, din, din, other_a, other_b);

  -- Each iteration and block too.
  each : for index in 0 to 1 generate
    shared variable count : natural := index * 10;
  begin
    inner : block
      shared variable step : natural := index + 1;
    begin
      writer : process
      begin
        wait for 1 ns;
        count := count + step;
        wait for 2 ns;
        step := 100;
        wait;
      end process;

      reader : process
      begin
        wait for 2 ns;
        seen(index) <= count;
        wait for 2 ns;
        seen(index) <= count + step;
        wait;
      end process;
    end block;
  end generate;

  main : process
    variable old : integer;
    variable was : natural;
    variable first, last : natural;
  begin
    -- What a declaration says they start at, or the leftmost value.
    assert colour = red and vector = x"00" and ratio = 0.5 and pair.count = 3 severity failure;
    assert nothing'length = 0 severity failure;

    wait for 2 ns;
    wait for 0 ns;
    assert seen = (1, 12) report "an iteration's own variable" severity failure;
    wait for 2 ns;
    wait for 0 ns;
    assert seen = (101, 112) report "a block's own variable" severity failure;

    -- Whole, in parts, and as an actual.
    pair.bits(3 downto 0) := x"F";
    assert pair.bits = x"5F" and pair.count = 3 severity failure;
    bump(pair.count, old);
    assert pair.count = 4 and old = 3 severity failure;
    bump(small, old);
    assert small = 5 and old = 4 severity failure;
    set_all(pairs, 7);
    assert pairs(1).count = 8 and pairs(3).count = 10 severity failure;
    pairs(2) := pair;
    pairs(1 to 2) := pairs(2 to 3);
    assert pairs(1).bits = x"5F" and pairs(2).count = 10 and pairs(3).count = 10
      severity failure;
    grid(1, 2) := 12;
    assert grid(1, 2) = 12 and grid(0, 2) = 0 severity failure;
    ratio := ratio * 3.0;
    assert ratio = 1.5 severity failure;

    -- A slice whose bounds only the run knows, an alias and an aggregate.
    first := 2;
    last := first + old - 1;
    vector(last downto first) := (others => '1');
    assert vector = "00111100" report "a moving slice" severity failure;
    upper := "1010";
    assert vector = "10101100" and upper(7 - 4) = '1' severity failure;
    (high, low) := vector;
    assert high = "1010" and low = "1100" severity failure;
    (high, low) := bit_vector'(low & high);
    assert high = "1100" and low = "1010" report "a swap" severity failure;

    -- Subprograms of the architecture and of packages.
    assert colour_after = green and colour_after = blue and colour_after = red severity failure;
    was := total;
    add(4);
    assert total = was + 4 severity failure;
    assert added(3) = was + 7 severity failure;
    assert total = was + 7 and hidden_calls = 2 severity failure;
    assert work.front.next_seen = 1 severity failure;
    assert work.front.next_seen = 2 severity failure;

    -- A line, and what is read from one.
    write(text, string'("abcd"));
    assert text'length = 4 severity failure;
    read(text, name);
    assert name = "abcd" report "read '" & name & "'" severity failure;
    write(text, total);
    writeline(output, text);

    -- What one port writes the other reads at the same address, whichever ran first.
    we_a <= '1';
    din <= x"A5";
    wait for 1 ns;
    clk_a <= '1';
    wait for 1 ns;
    clk_a <= '0';
    we_a <= '0';
    clk_b <= '1';
    wait for 1 ns;
    assert dout_a = x"A5" and dout_b = x"A5" severity failure;
    assert other_a = x"FF" and other_b = x"FF" severity failure;
    clk_b <= '0';
    we_b <= '1';
    din <= x"3C";
    wait for 1 ns;
    clk_b <= '1';
    wait for 1 ns;
    clk_a <= '1';
    wait for 1 ns;
    assert dout_a = x"3C" and dout_b = x"3C" severity failure;

    report "PASS shared_variables";
    std.env.finish;
  end process;
end architecture;
