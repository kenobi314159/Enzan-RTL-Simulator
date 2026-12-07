-- SPDX-License-Identifier: GPL-3.0-or-later
-- Record fields take their bounds from the object, also inside arrays and nested records.
entity tb is
end entity;

architecture test of tb is
  constant width : positive := 3;
  type rec is record
    number : integer;
    bits : bit_vector;
  end record;
  type rec_array is array (natural range <>) of rec;
  type outer is record
    child : rec;
    done : bit;
  end record;
  subtype small_rec is rec(bits(1 to width));
  subtype inherited is small_rec;
  signal empty : rec(bits(0 downto 1)) := (number => 6, bits => "");
  signal wrapped : outer(child(bits(0 to 1))) := ((9, "10"), '1');
  signal one : inherited := (number => 7, bits => "101");
  signal two : rec(bits(3 downto 0)) := (number => 4, bits => "0110");
  signal many : rec_array(0 to 1)(bits(1 to width));
begin
  process
    variable copy : many'subtype;
  begin
    assert empty.number = 6 and empty.bits'length = 0 severity failure;
    assert wrapped.child.number = 9 and wrapped.child.bits = "10" severity failure;
    assert one.bits'left = 1 and one.bits'right = width severity failure;
    assert two.bits'left = 3 and two.bits'right = 0 severity failure;
    assert one.bits = "101" and two.bits = "0110" severity failure;
    many <= (others => one);
    wait for 1 ns;
    assert many(0).number = 7 and many(1).bits = "101" severity failure;
    many(1) <= (8, "110");
    wait for 1 ns;
    copy := many;
    assert copy(1).number = 8 and copy(1).bits = "110" severity failure;
    copy(0 to 1) := many(0 to 1);
    assert copy(0).bits = "101" and copy(1).number = 8 severity failure;
    report "PASS record_constraints";
    std.env.finish;
  end process;
end architecture;
