-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Vectors written to a line and shown in messages, in binary, octal and hexadecimal, of which only
-- the run knows the length.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use std.textio.all;

entity tb is
end entity;

architecture test of tb is
begin
  process
    variable v : std_logic_vector(18 downto 0) := "1Z01X0011HL01011010";
    variable z : std_logic_vector(0 to 9) := "ZZZZZ01101";
    variable u : unsigned(12 downto 0) := "1011001110001";
    variable s : signed(12 downto 0) := "1011001110001";
    variable b : bit_vector(6 downto 0) := "1011001";
    variable l : line;
  begin
    for i in 0 to 18 loop
      hwrite(l, v(i downto 0));
      write(l, ' ');
      owrite(l, v(18 downto i), left, 9);
      write(l, v(i downto i / 2), right, 12);
      write(l, string'("|"));
      write(l, to_hstring(v(18 - i / 2 downto i / 2)) & "|" & to_string(v(18 downto 18 - i)) & "|");
      writeline(output, l);
    end loop;
    for i in 0 to 9 loop
      hwrite(l, z(i to 9));
      write(l, ' ');
      hwrite(l, z(0 to i));
      write(l, ' ');
      owrite(l, z(0 to i));
      write(l, ' ' & to_ostring(u(i + 2 downto 0)) & ' ' & to_hstring(u(12 downto i)));
      write(l, ' ' & to_string(u(12 downto i)));
      writeline(output, l);
    end loop;
    -- A first digit of fewer elements takes the sign of a signed value.
    for i in 0 to 12 loop
      write(l, to_hstring(s(i downto 0)) & ' ' & to_ostring(s(i downto 0)) & ' ');
      write(l, to_hstring(s(12 downto i)) & ' ' & to_hstring(std_logic_vector(s(i downto 0))));
      write(l, ' ');
      hwrite(l, s(i downto i / 2));
      writeline(output, l);
    end loop;
    for i in 6 downto 0 loop
      report "bits " & to_string(b(i downto 0)) & " " & to_string(b(6 downto i)) & " "
             & to_hstring(b(i downto 0)) & " " & to_ostring(b(6 downto i));
    end loop;
    report "PASS moving_digits";
    wait;
  end process;
end architecture;
