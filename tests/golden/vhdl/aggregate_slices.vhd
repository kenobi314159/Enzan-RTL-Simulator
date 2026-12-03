-- SPDX-License-Identifier: GPL-3.0-or-later
-- Array-valued choices place their value by position, even when directions differ.
entity tb is
end entity;

architecture test of tb is
  constant c : bit_vector(3 downto 0) := (3 downto 2 => bit_vector'("10"),
                                        1 downto 0 => bit_vector'("11"));
  signal source : bit_vector(1 downto 0) := "01";
  signal result : bit_vector(3 downto 0);
begin
  result <= (3 downto 2 => '1', 1 downto 0 => source);
  process
    variable a : bit_vector(0 to 3) := "1011";
    variable b : bit_vector(1 downto 0) := "01";
  begin
    assert c = "1011" severity failure;
    a := (0 to 1 => b, 2 to 3 => bit_vector'("00"));
    assert a = "0100" severity failure;
    a := (3 downto 0 => a);
    assert a = "0100" severity failure;
    wait for 1 ns;
    assert result = "1101" severity failure;
    source <= "10";
    wait for 1 ns;
    assert result = "1110" severity failure;
    report "PASS aggregate_slices";
    std.env.finish;
  end process;
end architecture;
