-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Two units a SystemVerilog testbench connects to arrays of other shapes than their ports'
-- (port_shapes.sv): one inverting a vector, and one turning an array of bytes round.
library ieee;
use ieee.std_logic_1164.all;

package lanes is
    type byte_array is array (natural range <>) of std_logic_vector(7 downto 0);
end package;

library ieee;
use ieee.std_logic_1164.all;

entity invert is
    generic ( Width : natural := 6 );
    port ( Din : in std_logic_vector(Width - 1 downto 0);
           Dout : out std_logic_vector(Width - 1 downto 0) );
end entity;

architecture rtl of invert is
begin
    Dout <= not Din;
end architecture;

library ieee;
use ieee.std_logic_1164.all;
use work.lanes.all;

entity reverse is
    port ( Din : in byte_array(2 downto 0);
           Dout : out byte_array(2 downto 0) );
end entity;

architecture rtl of reverse is
begin
    lanes : for lane in 0 to 2 generate
        Dout(lane) <= Din(2 - lane);
    end generate;
end architecture;
