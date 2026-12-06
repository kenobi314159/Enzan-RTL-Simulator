-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- A VHDL real port between the SystemVerilog testbench and RealGain (real_ports.sv).

entity real_stage is
    -- A boundary conversion takes a delta cycle.  The default real value is near the
    -- minimum representable number, so multiplying it by 1.5 would overflow at startup.
    port ( value : in real := 0.0;
           result : out real );
end entity;

architecture rtl of real_stage is
    component RealGain is
        port ( value : in real;
               result : out real );
    end component;

    signal gained : real := 0.0;
begin
    gain: RealGain port map ( value => value, result => gained );
    result <= gained + 2.0;
end architecture;
