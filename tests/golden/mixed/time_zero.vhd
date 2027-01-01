-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- What VHDL gives a SystemVerilog input from the start reaches it as an event of time zero, with
-- its edge: an initial value, a literal, and the default of a component's port left open or out.
-- A port the component declares and the module lacks is no error while nothing associates it.
-- A pull stands against the 'Z' a port takes from VHDL. Vivado's simulator gives the same values
-- but for the pulled port driven to '0', where it gives x, and refuses the port the module lacks.
library ieee;
use ieee.std_logic_1164.all;

entity tb is
end entity;

architecture test of tb is
    component sampler is
        port (
            a      : in  std_logic                    := '0';
            v      : in  std_logic_vector(1 downto 0) := "10";
            c      : in  std_logic                    := 'Z';
            absent : in  std_logic                    := '1';
            edges  : out std_logic_vector(1 downto 0);
            ad     : out std_logic;
            vd     : out std_logic_vector(1 downto 0);
            cd     : out std_logic
        );
    end component;

    type pairs is array (0 to 3) of std_logic_vector(1 downto 0);

    signal high          : std_logic                    := '1';
    signal low           : std_logic                    := '0';
    signal driven        : std_logic                    := '0';
    signal vector        : std_logic_vector(1 downto 0) := "01";
    signal edges, vd     : pairs;
    signal ad, cd        : std_logic_vector(0 to 3);
begin
    driven <= '0';

    from_signal_1 : sampler
        port map (a => high, v => vector, edges => edges(0), ad => ad(0), vd => vd(0), cd => cd(0));
    from_signal_0 : sampler
        port map (a => low, v => vector, c => driven, edges => edges(1), ad => ad(1), vd => vd(1),
                  cd => cd(1));
    from_literal : sampler
        port map (a => '1', v => "11", c => open, edges => edges(2), ad => ad(2), vd => vd(2),
                  cd => cd(2));
    from_default : sampler
        port map (a => open, edges => edges(3), ad => ad(3), vd => vd(3), cd => cd(3));

    process
    begin
        wait for 1 ns;
        assert ad = "1010" report "ad is " & to_string(ad) severity error;
        assert cd = "1011" report "cd is " & to_string(cd) severity error;
        assert vd(0) = "01" and vd(1) = "01" and vd(2) = "11" and vd(3) = "10"
            report "vd is wrong" severity error;
        assert edges(0) = "10" and edges(1) = "01" and edges(2) = "10" and edges(3) = "01"
            report "the edges are wrong" severity error;
        report "PASS time_zero";
        std.env.finish;
    end process;
end architecture;
