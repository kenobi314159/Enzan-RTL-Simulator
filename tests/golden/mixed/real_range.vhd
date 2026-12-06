-- SPDX-License-Identifier: GPL-3.0-or-later
-- A SystemVerilog source drives a constrained VHDL port that nothing reads.
entity real_range is
    port (value : in real range -2.0 to 2.0);
end entity;

architecture rtl of real_range is
begin
end architecture;
