-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Signals declared in packages: one signal however many units read, drive or wait for it, resolved
-- between their drivers, associated with ports and parameters whole and in parts, and reached
-- through a package's own subprograms. What each check expects is what GHDL 4.1 gives.
library ieee;
use ieee.std_logic_1164.all;

package status is
    type channel is record
        request : std_logic;
        data    : std_logic_vector(3 downto 0);
    end record;
    type channels is array (0 to 2) of channel;

    signal clk   : bit                          := '0';
    signal bus_s : std_logic_vector(15 downto 0) := (others => 'Z');
    signal lanes : channels := (others => (request => 'Z', data => (others => 'Z')));
    signal count : natural                      := 3;

    procedure send(signal lane : inout channel; value : in std_logic_vector(3 downto 0));
    impure function lane_data(index : natural) return std_logic_vector;

    -- Two signals of one name, apart in packages of their own.
    package north is
        signal level : natural := 1;
    end package;
    package south is
        signal level : natural := 2;
    end package;
end package;

package body status is
    procedure send(signal lane : inout channel; value : in std_logic_vector(3 downto 0)) is
    begin
        lane.data    <= value;
        lane.request <= '1';
        wait until clk = '1';
        lane.request <= '0';
    end procedure;

    impure function lane_data(index : natural) return std_logic_vector is
    begin
        return lanes(index).data;
    end function;
end package body;

library ieee;
use ieee.std_logic_1164.all;
use work.status.all;

entity follower is
    generic (which : natural);
    port (
        clock : in  bit;
        lane  : in  channel;
        slice : out std_logic_vector(3 downto 0);
        seen  : out natural
    );
end entity;

architecture test of follower is
    signal edges : natural := 0;
begin
    -- The package's signal by name and through a port are one signal, with one event.
    process (clock)
    begin
        if clock'event and clock = '1' and clk'event then
            edges <= edges + 1;
        end if;
    end process;
    seen                       <= edges;
    slice                      <= lane.data;
    bus_s(3 downto 0)          <= lane.data;
    bus_s(4 + which)           <= lane.request;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use work.status.all;

entity tb is
end entity;

architecture test of tb is
    type naturals is array (0 to 1) of natural;
    signal seen : naturals;
    alias low is bus_s(3 downto 0);
begin
    clk <= not clk after 5 ns when now < 40 ns;

    followers : for i in 0 to 1 generate
        f : entity work.follower
            generic map (which => i)
            port map (clock => clk, lane => lanes(i),
                      slice => bus_s(8 + 4 * i + 3 downto 8 + 4 * i), seen => seen(i));
    end generate;

    count <= count + 1 when clk'event and clk = '1';

    process
    begin
        assert count = 3 and lanes(2).data = "ZZZZ" report "initial values" severity failure;
        send(lanes(0), "0011");
        wait for 1 ns;
        assert lane_data(0) = "0011" and low = "0011" report "one lane" severity failure;
        assert bus_s = "ZZZZ0011ZZZ00011" report "the bus" severity failure;
        lanes(1).data <= "0101";
        wait for 1 ns;
        assert low = "0XX1" report "two drivers" severity failure;
        wait until count = 6;
        assert now = 25 ns report "waiting for a package's signal" severity failure;
        wait for 1 ns;
        assert seen(0) = 3 and seen(1) = 3 report "events through a port" severity failure;
        assert north.level = 1 and south.level = 2 report "nested packages" severity failure;
        north.level <= 5;
        wait for 1 ns;
        assert north.level = 5 and south.level = 2 report "one nested driven" severity failure;
        report "PASS package_signals";
        wait;
    end process;
end architecture;
