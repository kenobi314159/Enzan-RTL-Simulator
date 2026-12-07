-- SPDX-License-Identifier: GPL-3.0-or-later
-- The predefined BIT and BOOLEAN edge functions require an event and the new level.
entity tb is end;
architecture test of tb is
  signal b : bit := '0';
  signal flag : boolean := false;
  signal bits : bit_vector(1 downto 0) := "00";
  signal rises, falls : integer := 0;
  signal bool_rises, bool_falls : integer := 0;
  signal element_rises, element_falls : integer := 0;
begin
  process(b)
  begin
    if rising_edge(b) then rises <= rises + 1; end if;
    if falling_edge(b) then falls <= falls + 1; end if;
  end process;
  process(bits)
  begin
    if rising_edge(bits(0)) then element_rises <= element_rises + 1; end if;
    if falling_edge(bits(0)) then element_falls <= element_falls + 1; end if;
  end process;
  process(flag)
  begin
    if rising_edge(flag) then bool_rises <= bool_rises + 1; end if;
    if falling_edge(flag) then bool_falls <= bool_falls + 1; end if;
  end process;
  process
  begin
    assert not rising_edge(b) and not falling_edge(b) severity failure;
    assert not rising_edge(flag) and not falling_edge(flag) severity failure;
    bits(1) <= '1';
    wait for 1 ns;
    assert element_rises = 0 and element_falls = 0 severity failure;
    bits(0) <= '1';
    b <= '1'; flag <= true;
    wait for 1 ns;
    assert rises = 1 and falls = 0 and bool_rises = 1 and bool_falls = 0 severity failure;
    assert element_rises = 1 and element_falls = 0 severity failure;
    b <= '1'; flag <= true;
    wait for 1 ns;
    assert rises = 1 and falls = 0 and bool_rises = 1 and bool_falls = 0 severity failure;
    b <= '0'; flag <= false;
    bits(0) <= '0';
    wait for 1 ns;
    assert rises = 1 and falls = 1 and bool_rises = 1 and bool_falls = 1 severity failure;
    assert element_rises = 1 and element_falls = 1 severity failure;
    assert not rising_edge(b) and not falling_edge(b) severity failure;
    report "PASS predefined_edges";
    std.env.finish;
  end process;
end architecture;
