-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- numeric_std's and numeric_bit's "/", rem and mod by divisors known only at run time: every pair
-- of short operands, held to what the same operators give on integers; operands of different
-- lengths and of an integer; ones wider than an integer, held to quotient * divisor + remainder;
-- metavalues; and a constant, divided before the run.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity tb is
end entity;

architecture test of tb is
  constant hundred : unsigned(7 downto 0) := to_unsigned(100, 8);
  constant seventh : unsigned(7 downto 0) := hundred / 7;

  signal value : unsigned(7 downto 0) := (others => '0');
  signal tens, ones : unsigned(7 downto 0);
begin
  -- The digits of a number, as a design divides.
  tens <= value / 10;
  ones <= value mod 10;

  process
    variable u : unsigned(3 downto 0);
    variable v : unsigned(4 downto 0);
    variable s : signed(3 downto 0);
    variable t : signed(4 downto 0);
    variable b : ieee.numeric_bit.unsigned(3 downto 0);
    variable c : ieee.numeric_bit.signed(3 downto 0);
    variable wide, product : unsigned(99 downto 0);
    variable divisor : unsigned(69 downto 0);
    variable whole : unsigned(99 downto 0);
    variable rest : unsigned(69 downto 0);
  begin
    for i in 0 to 15 loop
      for j in 1 to 31 loop
        u := to_unsigned(i, 4);
        v := to_unsigned(j, 5);
        assert to_integer(u / v) = i / j report "unsigned /" severity error;
        assert to_integer(u rem v) = i rem j report "unsigned rem" severity error;
        assert to_integer(u mod v) = i mod j report "unsigned mod" severity error;
      end loop;
      v := to_unsigned(i + 1, 5);
      assert to_integer(v / 3) = (i + 1) / 3 and to_integer(v mod 3) = (i + 1) mod 3
        report "unsigned by natural" severity error;
      assert to_integer(29 / v) = 29 / (i + 1) and to_integer(29 rem v) = 29 rem (i + 1)
        report "natural by unsigned" severity error;
      t := to_signed(i - 16, 5);
      assert to_integer(t / (-3)) = (i - 16) / (-3) and to_integer(t mod 3) = (i - 16) mod 3
        report "signed by integer" severity error;
    end loop;

    for i in -8 to 7 loop
      for j in -16 to 15 loop
        next when j = 0;
        s := to_signed(i, 4);
        t := to_signed(j, 5);
        -- The one quotient that four bits do not hold.
        if i /= -8 or j /= -1 then
          assert to_integer(s / t) = i / j report "signed /" severity error;
        end if;
        assert to_integer(s rem t) = i rem j report "signed rem" severity error;
        assert to_integer(s mod t) = i mod j report "signed mod" severity error;
      end loop;
    end loop;

    for i in 0 to 15 loop
      for j in 1 to 15 loop
        b := ieee.numeric_bit.to_unsigned(i, 4);
        b := ieee.numeric_bit."/"(b, ieee.numeric_bit.to_unsigned(j, 4));
        assert ieee.numeric_bit.to_integer(b) = i / j report "bit /" severity error;
      end loop;
    end loop;
    c := ieee.numeric_bit.to_signed(-7, 4);
    c := ieee.numeric_bit."mod"(c, ieee.numeric_bit.to_signed(3, 4));
    assert ieee.numeric_bit.to_integer(c) = 2 report "bit mod" severity error;

    wide := x"9e3779b97f4a7c15f39cc0605";
    divisor := "00" & x"00000000123456789";
    for i in 0 to 20 loop
      whole := wide / divisor;
      rest := wide rem divisor;
      product := resize(whole * divisor, 100);
      assert product + rest = wide and rest < divisor report "wide" severity error;
      wide := rotate_left(wide, 13);
      divisor := divisor + divisor + i;
    end loop;

    u := "1X00";
    v := "00011";
    u := u / v;
    assert u(3) = 'X' and u(0) = 'X' report "metavalue" severity error;

    assert to_integer(seventh) = 14 report "constant" severity error;
    for i in 0 to 255 loop
      value <= to_unsigned(i, 8);
      wait for 1 ns;
      assert to_integer(tens) = i / 10 and to_integer(ones) = i mod 10
        report "digits" severity error;
    end loop;

    report "PASS vector_division";
    wait;
  end process;
end architecture;
