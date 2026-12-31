-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Functions whose string result has a length only the run knows, called in messages, comparisons,
-- arguments, initial values and assignments to strings of a fixed length.

use std.textio.all;

entity tb is
end entity;

architecture test of tb is
  signal sg : integer := 42;
  function int2str(int : integer) return string is
  begin
    return integer'image(int);
  end function;

  function pad(int : integer) return string is
    variable str : string(1 to 3);
  begin
    if int < 10 then
      str := '0' & '0' & integer'image(int);
    elsif int < 100 then
      str := '0' & integer'image(int);
    else
      str := integer'image(int);
    end if;
    return str;
  end function;

  function both(a, b : integer) return string is
    constant x : string := int2str(a);
    variable y : string(1 to x'length + 2) := (others => '-');
    variable z : string(1 to 4) := "abcd";
  begin
    y(1) := '<';
    for i in x'range loop
      y(i + 1) := x(i);
    end loop;
    if x'length > 1 then
      return y & int2str(b) & z(1 to b);
    end if;
    return "";
  end function;

  function copy(s : string) return string is
  begin
    return "[" & s & "]" & integer'image(s'length);
  end function;

  procedure tell(s : string) is
    constant c : string := s;
    constant d : string := s & "!" & integer'image(sg);
  begin
    report c & " " & d & " " & integer'image(d'length) & " " & integer'image(c'length);
  end procedure;
begin
  process
    variable l : line;
    variable i : integer := 5;
    variable s : string(1 to 3);
  begin
    write(l, int2str(i));
    writeline(output, l);
    report int2str(i * 100);
    s := int2str(i * 100);
    report s & "." & pad(i) & "." & pad(sg) & "." & pad(123);
    if int2str(i) = "5" then
      report "five";
    end if;
    if int2str(i) & "x" /= "5" then
      report "not five";
    end if;
    s := "n" & int2str(i * 10);
    report s;
    report "first " & integer'image(i * 77)(1) & int2str(i * 77)(2) & " " & int2str(i * 77)(2 to 3);
    for k in 0 to 3 loop
      report "both " & both(k * 5, k) & "|";
      report copy(int2str(k * 7)) & copy(copy("a"));
      tell(int2str(k));
      tell("k" & integer'image(k * 100));
      write(l, both(10, k), right, 12);
      writeline(output, l);
    end loop;
    report "PASS string_functions";
    wait;
  end process;
end architecture;
