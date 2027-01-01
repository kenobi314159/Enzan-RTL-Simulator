-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Slices whose bounds call functions of a signal, rotations and shifts by a count the run gives,
-- functions that call themselves or each other, aggregates and literals that say their own bounds,
-- and a line's characters as a string: `l.all`, its slices and a file's name.

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use std.textio.all;

entity tb is
  generic (n : natural := 4; choose : boolean := true);
end entity;

architecture test of tb is
  type name_t is record
    chars : string(1 to 40);
    len   : natural;
  end record;

  signal name   : name_t := (chars => (others => ' '), len => 0);
  signal data   : std_logic_vector(63 downto 0) := x"0123456789ABCDEF";
  signal word   : unsigned(1 downto 0) := "01";
  signal lane, bytes : std_logic_vector(15 downto 0);
  signal src    : std_logic := '1';
  signal held   : std_logic_vector(n - 1 downto 0) := "0101";
  signal sent   : std_logic_vector(n - 1 downto 0);
  signal single : std_logic_vector(0 downto 0);

  function pick(condition : boolean; yes, no : unsigned) return unsigned is
  begin
    if condition then
      return yes;
    else
      return no;
    end if;
  end function;

  function factorial(count : natural) return natural is
  begin
    if count < 2 then
      return 1;
    end if;
    return count * factorial(count - 1);
  end function;

  function reversed(value : std_logic_vector; steps : natural) return std_logic_vector is
    variable result : std_logic_vector(value'length - 1 downto 0) := value;
  begin
    if steps > 0 then
      result := reversed(result(result'high - 1 downto 0) & result(result'high), steps - 1);
    end if;
    return result;
  end function;

  function named(value : string) return name_t is
    variable result : name_t := (chars => (others => ' '), len => 0);
  begin
    result.len := value'length;
    result.chars(1 to result.len) := value;
    return result;
  end function;

  procedure show(value : string) is
    variable l : line;
  begin
    write(l, string'(""));
    write(l, value);
    writeline(output, l);
  end procedure;
begin
  lane  <= data((to_integer(word) + 1) * 16 - 1 downto to_integer(word) * 16);
  bytes <= data(8 * to_integer(word) + 15 downto to_integer(word) * 8);
  sent  <= (n - 1 downto 0 => src) and not held;
  single <= "" & src and '1';

  process
    variable v     : std_logic_vector(6 downto 0) := "1100101";
    variable u     : unsigned(6 downto 0) := "1100101";
    variable l, m  : line;
    variable state : file_open_status;
    file f         : text;
  begin
    for i in 0 to 3 loop
      word <= to_unsigned(i, 2);
      if i = 3 then
        word <= "10";
      end if;
      wait for 1 ns;
      show(to_hstring(lane) & " " & to_hstring(bytes));
    end loop;
    show(to_string(sent) & " " & to_string(single));

    for i in -9 to 9 loop
      show(to_string(v ror i) & " " & to_string(v rol i) & " " & to_string(u ror i) & " "
           & to_string(u rol i));
      show(to_string(v srl i) & " " & to_string(v sll i) & " " & to_string(u srl i) & " "
           & to_string(u sll i));
    end loop;

    show(to_string(pick(choose, to_unsigned(5, n), to_unsigned(9, 2 * n))));
    show(to_string(pick(not choose, to_unsigned(5, n), to_unsigned(9, 2 * n))));
    for i in 0 to 5 loop
      show(integer'image(factorial(i)) & " " & to_string(reversed(v, i)));
    end loop;

    name <= named("computed_lengths.txt");
    wait for 1 ns;
    file_open(state, f, name.chars(1 to name.len), write_mode);
    show(file_open_status'image(state));
    write(l, string'("hello"));
    writeline(f, l);
    file_close(f);
    file_open(f, name.chars(1 to name.len), read_mode);
    readline(f, l);
    file_close(f);
    file_open(state, f, "no_" & name.chars(1 to name.len), read_mode);
    show(file_open_status'image(state));

    show(l.all);
    for i in 0 to 5 loop
      show("<" & l(1 to i) & ">" & l(i + 1 to l'length));
    end loop;
    write(m, l.all & string'("!"));
    write(m, l.all);
    show(m.all);
    report "PASS computed_lengths";
    wait;
  end process;
end architecture;
