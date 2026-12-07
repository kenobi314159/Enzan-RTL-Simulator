-- SPDX-License-Identifier: GPL-3.0-or-later
entity tb is
  generic (choice : integer := 0; delay_ps : integer := -1);
end entity;

architecture test of tb is
  signal s : bit;
begin
  process
    variable d : time := delay_ps * 1 ps;
  begin
    report "before delay";
    if choice = 0 then
      wait for d;
    else
      s <= '1' after d;
      wait for 1 ns;
    end if;
    report "after delay";
    std.env.finish;
  end process;
end architecture;
