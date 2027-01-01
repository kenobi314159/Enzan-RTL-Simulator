-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Constants of a package that build on each other through functions. Each is computed once: were
-- one computed at every use, the last would take 4**14 calls. A constant whose value depends on
-- where it is, a subprogram's or a generic package's, is computed for each.

package steps is
    type counts is array (natural range <>) of integer;
    function step(a, b, c, d : integer) return integer;
    function shifted(v : counts) return counts;
    function scaled(n : integer) return integer;
end package;

package body steps is
    function step(a, b, c, d : integer) return integer is
    begin
        return (a + b + c + d) mod 1000 + 1;
    end function;

    function shifted(v : counts) return counts is
        variable r : counts(0 to v'length - 1);
    begin
        for i in r'range loop
            r(i) := v(v'low + (i + 1) mod v'length) + v(v'low + i) + 7;
        end loop;
        return r;
    end function;

    function scaled(n : integer) return integer is
        constant FACTOR : integer := n * 10;
    begin
        return FACTOR + 1;
    end function;
end package body;

use work.steps.all;

package chain is
    constant C0 : integer := 1;
    constant C1 : integer := step(C0, C0, C0, C0);
    constant C2 : integer := step(C1, C1, C1, C1);
    constant C3 : integer := step(C2, C2, C2, C2);
    constant C4 : integer := step(C3, C3, C3, C3);
    constant C5 : integer := step(C4, C4, C4, C4);
    constant C6 : integer := step(C5, C5, C5, C5);
    constant C7 : integer := step(C6, C6, C6, C6);
    constant C8 : integer := step(C7, C7, C7, C7);
    constant C9 : integer := step(C8, C8, C8, C8);
    constant C10 : integer := step(C9, C9, C9, C9);
    constant C11 : integer := step(C10, C10, C10, C10);
    constant C12 : integer := step(C11, C11, C11, C11);
    constant C13 : integer := step(C12, C12, C12, C12);
    constant C14 : integer := step(C13, C13, C13, C13);
    constant LATE : integer;

    constant T0 : counts(0 to 3) := (1, 2, 3, 4);
    constant T1 : counts(0 to 3) := shifted(T0);
    constant T2 : counts(0 to 3) := shifted(T1);
    constant T3 : counts(0 to 3) := shifted(T2);
    constant T4 : counts(0 to 3) := shifted(T3);
    constant T5 : counts(0 to 3) := shifted(T4);
    constant T6 : counts(0 to 3) := shifted(T5);
    constant T7 : counts(0 to 3) := shifted(T6);
    constant T8 : counts(0 to 3) := shifted(T7);
    constant T9 : counts(0 to 3) := shifted(T8);
    constant T10 : counts(0 to 3) := shifted(T9);
    constant T11 : counts(0 to 3) := shifted(T10);
    constant T12 : counts(0 to 3) := shifted(T11);
    constant T13 : counts(0 to 3) := shifted(T12);
    constant T14 : counts(0 to 3) := shifted(T13);
    constant DOWN : counts(3 downto 0) := shifted(T14);
    constant OPEN_BOUNDS : counts := shifted(T14);
end package;

package body chain is
    constant LATE : integer := step(C14, C14, C13, C0) + T14(2);
end package body;

package sized is
    generic (WIDTH : integer);
    constant DOUBLE : integer := WIDTH * 2;
end package;

package small is new work.sized generic map (WIDTH => 3);

package large is new work.sized generic map (WIDTH => 20);

use work.steps.all;

entity sub is
    generic (N : integer; WANTED : integer);
end entity;

architecture a of sub is
    constant LOCAL : integer := N * work.chain.C1;
    signal s : bit_vector(scaled(N) + LOCAL - 1 downto 0);
begin
    process
    begin
        assert s'length = WANTED report "sub: " & integer'image(s'length);
        wait;
    end process;
end architecture;

entity tb is
end entity;

use work.steps.all;
use work.chain.all;

architecture test of tb is
    signal a : bit_vector(work.small.DOUBLE - 1 downto 0);
    signal b : bit_vector(work.large.DOUBLE - 1 downto 0);
    signal c : bit_vector(LATE mod 100 downto 0);
    signal d : bit_vector(DOWN(3) downto DOWN(3) - 5);
    signal e : bit_vector(OPEN_BOUNDS'range);
begin
    one : entity work.sub generic map (N => 1, WANTED => 16);

    two : entity work.sub generic map (N => 2, WANTED => 31);

    process
    begin
        assert a'length = 6 and b'length = 40 report "generic packages";
        assert C14 = 941 and LATE = 155882 and c'length = 83 report "chain";
        assert T14 = (155769, 155513, 155513, 155769) report "tables";
        assert DOWN = (311289, 311033, 311289, 311545) and OPEN_BOUNDS = DOWN
            report "matched by position";
        assert d'left = 311289 and d'right = 311284 and e'length = 4 report "bounds";
        report "PASS package_constants";
        wait;
    end process;
end architecture;
