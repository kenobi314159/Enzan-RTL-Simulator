// SPDX-License-Identifier: GPL-3.0-or-later
// The out-of-range value must be rejected even though the VHDL input is unread.
`timescale 1ns / 1ps
module tb;
    real value = 0.0;
    real_range dut(.value(value));
    initial begin
        #1 value = 3.0;
        #1 $display("FAIL: out-of-range real was accepted");
        $finish;
    end
endmodule
