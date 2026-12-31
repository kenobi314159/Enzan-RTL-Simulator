-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- An address decoder a SystemVerilog testbench instantiates (array_generics.sv), configured by
-- generics of array types: booleans, vectors, integers and strings, some of them as long as other
-- generics say, and with defaults computed from the generics before them.
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

package decoder_types is
    type flag_array is array (natural range <>) of boolean;
    type vector_array is array (natural range <>) of std_logic_vector;
    type integer_array is array (natural range <>) of integer;
    type small is range -8 to 7;
    type small_array is array (positive range <>) of small;
    type name_array is array (natural range <>) of string(1 to 3);
    type window is record
        first, last : natural;
    end record;

    function every (count, width, step : natural) return vector_array;
end package;

package body decoder_types is
    function every (count, width, step : natural) return vector_array is
        variable bases : vector_array(0 to count - 1)(width - 1 downto 0);
    begin
        for index in bases'range loop
            bases(index) := std_logic_vector(to_unsigned(index * step, width));
        end loop;
        return bases;
    end function;
end package body;

library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use work.decoder_types.all;

entity decoder is
    generic ( Ports : natural := 2;
              Width : natural := 8;
              -- Twice the ports, unless it is set.
              Spare : natural := Ports * 2;
              Used : flag_array(Ports - 1 downto 0) := (others => true);
              Bases : vector_array(0 to Ports - 1)(Width - 1 downto 0) := every(Ports, Width, 16);
              Mask : std_logic_vector(Width - 1 downto 0) := (others => '1');
              -- Open: as long as what sets them.
              Weights : integer_array := (1, 2);
              Offsets : small_array := (1 => 0);
              Open_Bases : vector_array := (0 => "0");
              Names : name_array := (0 => "one", 1 => "two");
              Limit : window := (first => 3, last => 9) );
    port ( Address : in std_logic_vector(Width - 1 downto 0);
           Hit : out std_logic_vector(Ports - 1 downto 0);
           Room : out std_logic_vector(Spare - 1 downto 0);
           Weight : out integer;
           Offset : out integer;
           Low : out std_logic_vector(Open_Bases'length * Open_Bases'element'length - 1 downto 0);
           Name : out std_logic_vector(23 downto 0);
           Last : out integer );
end entity;

architecture rtl of decoder is
begin
    process (all) is
        variable total : integer;
    begin
        for port_index in 0 to Ports - 1 loop
            Hit(port_index) <= '0';
            if Used(port_index) and (Address and Mask) = Bases(port_index) then
                Hit(port_index) <= '1';
            end if;
        end loop;

        total := 0;
        for index in Weights'range loop
            total := total * 10 + Weights(index);
        end loop;
        Weight <= total;
        Offset <= integer(Offsets(Offsets'right)) * 100 + Offsets'right;
        for index in Open_Bases'range loop
            Low((index + 1) * Open_Bases'element'length - 1 downto index * Open_Bases'element'length)
                <= Open_Bases(index);
        end loop;
        for index in 1 to 3 loop
            Name(31 - 8 * index downto 24 - 8 * index) <= std_logic_vector(
                to_unsigned(character'pos(Names(Names'right)(index)), 8));
        end loop;
    end process;
    Room <= (others => '1');
    Last <= Limit.last;
end architecture;
