-- SPDX-License-Identifier: GPL-3.0-or-later
-- Each choice must stop at the operation, before the report after it.
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity tb is
  generic (choice : integer := 0);
end entity;

architecture test of tb is
begin
  process
    variable i : integer := 5;
    variable z : integer := 0;
    variable t : time := 5 ns;
    variable zero_time : time := 0 ns;
    variable r : real := 5.0;
    variable zero_real : real := 0.0;
    variable u : unsigned(7 downto 0) := "00000101";
    variable zero_vector : unsigned(7 downto 0) := "00000000";
  begin
    report "before division";
    case choice is
      when 0 => i := i / z;
      when 1 => i := i rem z;
      when 2 => i := i mod z;
      when 3 => t := t / z;
      when 4 => i := t / zero_time;
      when 5 => r := r / zero_real;
      when 6 => u := u / zero_vector;
      when 7 => u := u mod zero_vector;
      when others => report "invalid choice" severity failure;
    end case;
    report "after division";
    wait;
  end process;
end architecture;
