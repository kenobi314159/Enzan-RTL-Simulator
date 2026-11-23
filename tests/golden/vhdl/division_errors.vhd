-- SPDX-License-Identifier: GPL-3.0-or-later
-- Each choice must stop at the operation, before the report after it.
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
  begin
    report "before division";
    case choice is
      when 0 => i := i / z;
      when 1 => i := i rem z;
      when 2 => i := i mod z;
      when 3 => t := t / z;
      when 4 => i := t / zero_time;
      when 5 => r := r / zero_real;
      when others => report "invalid choice" severity failure;
    end case;
    report "after division";
    wait;
  end process;
end architecture;
