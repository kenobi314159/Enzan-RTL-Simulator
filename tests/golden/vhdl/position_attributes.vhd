-- SPDX-License-Identifier: GPL-3.0-or-later
-- Scalar position attributes respect the direction of their prefix subtype.
entity tb is end;
architecture test of tb is
  type backwards is range 10 downto 0;
  type colour is (red, green, blue);
  subtype descending is colour range blue downto red;
  constant c : colour := descending'leftof(green);
begin
  process
    variable i : integer := 1;
    variable b : backwards := 1;
    variable e : colour := green;
    variable n : integer := 3;
    subtype dynamic_down is integer range n downto 0;
  begin
    assert integer'leftof(i) = 0 and integer'rightof(i) = 2 severity failure;
    assert backwards'leftof(b) = 2 and backwards'rightof(b) = 0 severity failure;
    assert colour'leftof(e) = red and colour'rightof(e) = blue severity failure;
    assert descending'leftof(e) = blue and descending'rightof(e) = red severity failure;
    assert c = blue severity failure;
    assert dynamic_down'leftof(i) = 2 and dynamic_down'rightof(i) = 0 severity failure;
    report "PASS position_attributes";
    std.env.finish;
  end process;
end architecture;
