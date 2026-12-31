-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Slices whose length only the run knows: assigned to signals, with a delay and without, to
-- variables and to fields of records; taken from slices, from concatenations of them and from
-- values of a fixed length; null ones; and reduced by the reduction operators. What each check
-- expects is what GHDL 4.1 gives.
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity tb is
end entity;

architecture test of tb is
    type text_line is record
        len : natural;
        arr : string(1 to 8);
    end record;
    type pairs is array (natural range <>) of std_logic_vector(1 downto 0);

    signal d      : std_logic_vector(31 downto 0) := x"12345678";
    signal q      : std_logic_vector(31 downto 0) := (others => '0');
    signal up     : std_logic_vector(0 to 15)     := (others => '0');
    signal timed  : std_logic_vector(7 downto 0)  := (others => '0');
    signal many   : pairs(0 to 3)                 := (others => "00");
    signal n      : natural                       := 8;
    signal joined : std_logic_vector(7 downto 0)  := (others => 'Z');

    function named(name : string) return text_line is
        variable result : text_line;
    begin
        result.len                 := name'length;
        result.arr                 := (others => '.');
        result.arr(1 to result.len) := name;
        return result;
    end function;

    function round_up(value : unsigned; width : natural) return unsigned is
        variable v : unsigned(value'high downto value'low) := value;
    begin
        v(value'low + width - 1 downto value'low) := (others => '0');
        if (or value(value'low + width - 1 downto value'low)) = '1' then
            v := v + 2 ** width;
        end if;
        return v;
    end function;
begin
    -- Another process's driver of the elements the slice below leaves.
    joined(7) <= '1';

    process
        variable v    : std_logic_vector(15 downto 0);
        variable size : natural;
    begin
        wait for 1 ns;
        q(n - 1 downto 0) <= d(n + 7 downto 8);
        wait for 1 ns;
        assert q = x"00000056" report "a slice of a slice" severity failure;
        q(2 * n - 1 downto n) <= x"ab";
        q(3 * n - 1 downto 2 * n + 4) <= d(n - 5 downto 0);
        wait for 1 ns;
        assert q = x"0080ab56" report "values of a fixed length" severity failure;
        q(n + 11 downto 4) <= x"9" & d(n - 1 downto 0) & "00" & '1' & d(28);
        wait for 1 ns;
        assert q = x"00897836" report to_hstring(q) & " from a concatenation" severity failure;
        q(n - 1 downto n) <= d(n - 1 downto n);
        q(n - 9 + 32 downto n + 16) <= (others => '1');
        wait for 1 ns;
        assert q = x"ff897836" report to_hstring(q) & " null, and others" severity failure;

        up(n to n + n / 2 - 1) <= x"c";
        up(0 to n - 7)         <= "10";
        wait for 1 ns;
        assert up = x"80c0" report "ascending" severity failure;
        many(n / 8 to n / 4) <= ("01", "10");
        wait for 1 ns;
        assert many(0) = "00" and many(1) = "01" and many(2) = "10" and many(3) = "00"
            report "an array of vectors" severity failure;

        timed(n - 1 downto n / 2) <= x"f" after 2 ns, x"3" after 4 ns;
        timed(n / 2 - 1 downto 0) <= transport x"5" after 3 ns;
        wait for 2 ns;
        wait for 0 ns;
        assert timed = x"f0" report "after 2 ns" severity failure;
        wait for 1 ns;
        assert timed = x"f5" report "after 3 ns" severity failure;
        wait for 1 ns;
        assert timed = x"35" report "after 4 ns" severity failure;

        joined(n - 6 downto 0) <= "010";
        wait for 1 ns;
        assert joined = "1ZZZZ010" report "beside another driver" severity failure;

        v    := (others => '1');
        size := 3;
        v(size + 3 downto size) := "0000";
        v(size - 1 downto 0)    := v(size + 1 downto size) & '0';
        assert v = x"ff80" report "variables" severity failure;
        assert (or v(size + 3 downto 0)) = '0' and (and v(15 downto size + 5)) = '1'
            and (xor v(size + 6 downto 0)) = '1' and (nor v(size downto 0)) = '1'
            and (nand v(size + 5 downto 1)) = '1' report "reductions" severity failure;
        v(size) := 'X';
        assert (or v(size + 1 downto 0)) = 'X' and (and v(size + 1 downto 0)) = '0'
            report "reductions of a metavalue" severity failure;

        assert named("abc").arr = "abc....." and named("").len = 0
            report "a field of a record" severity failure;
        assert round_up(to_unsigned(17, 8), 4) = 32 and round_up(to_unsigned(32, 8), 4) = 32
            and round_up(to_unsigned(17, 8), size) = 24 report "round_up" severity failure;
        report "PASS moving_slices";
        wait;
    end process;
end architecture;
