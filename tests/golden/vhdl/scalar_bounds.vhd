-- SPDX-License-Identifier: GPL-3.0-or-later
entity tb is
  generic (choice : integer := 0);
end entity;

architecture test of tb is
  subtype small is integer range 1 to 10;
  subtype small_real is real range -10.0 to 10.0;
  subtype small_time is time range 0 ns to 10 ns;
  subtype abc is character range 'a' to 'c';
  subtype signed_small is integer range -5 to 100;
  type char_table is array (0 to 1) of character;
  constant good_table : char_table := ('a', 'c');
  constant bad_table : char_table := ('a', 'd');
  signal s : small := 1;
  function local_value(value : integer) return integer is
    variable local : small := value;
  begin
    return local;
  end function;
  function bounded_arg(value : small) return integer is
    variable copy : integer := value;
  begin
    return copy;
  end function;
  function bounded_return(value : integer) return small is
    variable copy : integer := value;
  begin
    return copy;
  end function;
  procedure dynamic_bound(variable lo : inout integer; hi, value : integer) is
    subtype local_range is integer range lo to hi;
    subtype inherited is local_range;
    variable x : inherited;
  begin
    assert x = lo severity failure;
    lo := 100;
    x := value;
  end procedure;
  procedure dynamic_down(variable hi : inout integer; lo, value : integer) is
    subtype local_range is integer range hi downto lo;
    variable x : local_range;
  begin
    assert x = hi severity failure;
    hi := 0;
    x := value;
  end procedure;
begin
  process
    variable x : small := 5;
    variable i : integer := 11;
    variable r : small_real := 0.0;
    variable rv : real := 10.5;
    variable t : small_time := 0 ns;
    variable tv : time := 11 ns;
    variable c : abc := 'a';
    variable cv : character := 'd';
    variable w : signed_small := 0;
    variable idx : integer := 1;
    variable lo : integer := 1;
    variable hi : integer := 10;
  begin
    report "before bounds check";
    case choice is
      when 0 => x := i;
      when 1 => i := 0; x := i;
      when 2 => s <= i;
      when 3 => x := local_value(i);
      when 4 => x := small(i);
      when 5 => x := bounded_arg(i);
      when 6 => x := bounded_return(i);
      when 7 => r := rv;
      when 8 => t := tv;
      when 9 => c := cv;
      when 10 => c := bad_table(idx);
      when 11 => rv := -10.5; r := rv;
      when 12 => c := good_table(idx); assert c = 'c' severity failure;
      when 13 => w := character'pos(cv); assert w = 100 severity failure;
      when 15 => dynamic_bound(lo, hi, 11);
      when 16 => dynamic_bound(lo, hi, 5);
      when 17 => dynamic_down(hi, lo, 5);
      when 18 => dynamic_down(hi, lo, 11);
      when 19 => lo := 10; hi := 1; dynamic_bound(lo, hi, 5);
      when others =>
        i := 1; x := i;
        i := 10; x := i; s <= i;
        rv := -10.0; r := rv;
        rv := 10.0; r := rv;
        wait for 1 ns;
        assert x = 10 and s = 10 severity failure;
    end case;
    report "after bounds check";
    std.env.finish;
  end process;
end architecture;
