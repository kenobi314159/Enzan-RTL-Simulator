-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- A component whose generic makes its vectors null, as one with no metadata is: null signals,
-- slices, concatenations, literals, aggregates and results of functions on its ports, loops over
-- them and elements of them in code that never runs, computed and compared as GHDL 4.1 has them.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity stage is
  generic (name : string; turn : positive; width : natural := 0);
  port (
    a : in std_logic_vector(width - 1 downto 0);
    u : in unsigned(width - 1 downto 0) := (others => '0');
    q : out std_logic_vector(width - 1 downto 0)
  );
end entity;

architecture test of stage is
  signal ones : natural := 0;
begin
  q <= a;

  process (a)
    variable count : natural;
  begin
    count := 0;
    for i in 0 to width - 1 loop
      if a(i) = '1' then
        count := count + 1;
      end if;
    end loop;
    if width > 0 then
      if a(0) = '1' then
        count := count + 100;
      end if;
    end if;
    ones <= count;
  end process;

  process
  begin
    wait for turn * ns;
    report name & " " & integer'image(a'length + u'length) & " " & integer'image(ones);
    wait;
  end process;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity tb is
  generic (n : natural := 0);
end entity;

architecture test of tb is
  function zeros(k : natural) return std_logic_vector is
  begin
    return (k - 1 downto 0 => '0');
  end function;

  function increment(x : unsigned) return unsigned is
  begin
    if x'length = 0 then
      return x;
    end if;
    return x + 1;
  end function;

  signal one, two : std_logic_vector(n - 1 downto 0);
  signal number, next_number : unsigned(n - 1 downto 0);
  signal full : std_logic_vector(7 downto 0) := x"a5";
  signal wide : std_logic_vector(7 downto 0);
  signal value : natural;
begin
  next_number <= increment(number);
  number <= to_unsigned(0, n);
  wide <= full & one;
  value <= to_integer(unsigned(one)) + number'length;

  whole : entity work.stage generic map ("whole", 1, n) port map (a => two, u => number, q => one);
  joined : entity work.stage generic map ("joined", 2, n) port map (a => one & two, q => open);
  sliced : entity work.stage generic map ("sliced", 3, n)
    port map (a => full(3 + n - 1 downto 3), q => open);
  quoted : entity work.stage generic map ("quoted", 4, n) port map (a => "", q => open);
  filled : entity work.stage generic map ("filled", 5, n) port map (a => (others => '0'), q => open);
  called : entity work.stage generic map ("called", 6, n) port map (a => zeros(n), q => open);
  converted : entity work.stage generic map ("converted", 7, n)
    port map (a => std_logic_vector(to_unsigned(0, n)), q => open);
  held : entity work.stage generic map ("held", 8, 8) port map (a => wide, q => open);

  process
  begin
    wait for 10 ns;
    report "value " & integer'image(value) & " " & integer'image(next_number'length);
    report "PASS null_ports";
    wait;
  end process;
end architecture;
