-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Reals as NEORV32's UART receiver has them: real generics folded into a constant, a real
-- signal counting down a baud period from math_real's round, comparisons, and conversions
-- between reals and integers either way; a real signal starting at a value of its own; and times
-- scaled by reals. What each check expects is what GHDL 4.1 gives.

library ieee;
use ieee.std_logic_1164.all;
use ieee.math_real.all;

entity tb is
  generic (fclk : real := 100.0e6; baud : real := 19.2e6);
end entity;

architecture test of tb is
  constant baud_val_c : real := fclk / baud;
  constant period_c : time := 1.0e9 / 156.25e6 * 1 ns;
  signal clk : std_ulogic := '0';
  signal baudcnt : real := 0.0;
  signal scale : real := 2.5;
  signal ticks : integer := 0;
  signal done : boolean := false;
  signal period : time := 10 ns;
  signal small : time := 10 fs;
begin
  clk <= not clk after 5 ns when not done;

  process (clk)
  begin
    if rising_edge(clk) then
      if baudcnt <= 0.0 then
        baudcnt <= round(baud_val_c);
        ticks <= ticks + 1;
      else
        baudcnt <= baudcnt - 1.0;
      end if;
    end if;
  end process;

  process
    variable r : real;
    variable i : integer;
  begin
    assert baud_val_c > 5.20 and baud_val_c < 5.21 report "baud_val_c" severity failure;
    assert scale = 2.5 and integer(scale * 2.0) = 5 report "scale starts at 2.5" severity failure;
    r := real(7) / 2.0;
    i := integer(r);
    assert i = 4 report "integer(3.5) is " & integer'image(i) severity failure;
    i := integer(-r);
    assert i = -4 report "integer(-3.5) is " & integer'image(i) severity failure;
    r := 2.0 ** 10;
    assert r = 1024.0 report "power" severity failure;
    -- Powers of what only the run knows.
    i := 3;
    assert 2 ** i = 8 and i ** 2 = 9 and (-i) ** i = -27 and i ** 0 = 1 report "integer powers"
      severity failure;
    assert scale ** 2 = 6.25 and scale ** (i - 1) = 6.25 and 2.0 ** (-i) = 0.125 report "real powers"
      severity failure;
    assert abs (-1.5) = 1.5 and floor(2.7) = 2.0 and ceil(2.2) = 3.0 report "math_real"
      severity failure;
    -- A time scaled by a real is the time nearest, folded (IEEE 1076 section 9.2.7) or not.
    assert period_c = 6400 ps and 2.5 * ns = 2500 ps and 1 ns / 0.4 = 2500 ps
      report "folded time" severity failure;
    assert period * 1.5 = 15 ns and 0.25 * period = 2500 ps and period / 0.8 = 12500 ps
      report "time by real" severity failure;
    assert -0.5 * period = -5 ns and small * 0.3334 = 3 fs and small * 0.38 = 4 fs
      report "rounded time" severity failure;
    wait for period * 0.5;
    assert now = 5 ns report "waited time" severity failure;
    wait for 195 ns;
    report "ticks " & integer'image(ticks);
    assert ticks = 4 report "ticks" severity failure;
    report "PASS reals";
    done <= true;
    wait;
  end process;
end architecture;
