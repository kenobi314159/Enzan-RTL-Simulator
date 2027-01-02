// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ports and nets connected to parts of vectors at fixed places, which the kernel copies without
// running the connection as a process: parts of one bit, of a word and of more than a word, within
// a word and across two, with unknown bits, onto a net that is forced meanwhile, and watched for an
// edge and for a change of the part alone. The case checks itself.

module invert #(parameter W = 1)(input [W-1:0] in, output [W-1:0] out);
    assign out = ~in;
endmodule

module tb;
    reg  [199:0] source;
    wire [199:0] sink;
    wire [99:0]  copied;
    wire [63:0]  whole;
    wire [64:0]  widest;
    reg  [64:0]  rises;
    reg  [64:0]  changes;
    integer      failures;

    invert #(1)  one(.in(source[131]), .out(sink[64]));
    invert #(7)  across(.in(source[66:60]), .out(sink[130:124]));
    invert #(64) word(.in(source[163:100]), .out(sink[63:0]));
    invert #(65) wider(.in(source[64:0]), .out(widest));
    assign copied[95:32] = source[95:32];
    assign whole = source[191:128];

    always @(posedge sink[64]) rises = rises + 1;
    always @(copied[70:60]) changes = changes + 1;

    task check(input [8*16-1:0] name, input [64:0] got, input [64:0] expected);
        if (got !== expected) begin
            $display("FAIL %0s: %h, not %h", name, got, expected);
            failures = failures + 1;
        end
    endtask

    task check_all;
        begin
            #1;
            check("one", sink[64], ~source[131] & 65'h1);
            check("across", sink[130:124], ~source[66:60] & 65'h7f);
            check("word", sink[63:0], {1'b0, ~source[163:100]});
            check("wider", widest, ~source[64:0]);
            check("copied", copied[95:32], source[95:32]);
            check("undriven", copied[99:96], 4'bzzzz);
            check("whole", whole, source[191:128]);
        end
    endtask

    initial begin
        failures = 0;
        source = 200'h0;
        check_all;
        rises = 0;
        changes = 0;
        source = {8'h5a, 64'h0123456789abcdef, 64'hfedcba9876543210, 64'hc3a5_96f0_0f69_5a3c};
        check_all;
        check("changes", changes, 1);

        // A part crossing two words, changed in the one and in the other, then unknown in both.
        source[63] = ~source[63];
        check_all;
        source[64] = ~source[64];
        check_all;
        check("changes", changes, 3);
        source[65:62] = 4'bx1z0;
        check_all;
        check("changes", changes, 4);

        // Outside the part watched, and the same value again.
        source[75:71] = ~source[75:71];
        check_all;
        source[65:62] = 4'bx1z0;
        check_all;
        check("changes", changes, 4);

        // What a force holds the source does not reach until it is released.
        force whole = 64'h1;
        source[191:128] = 64'hffff_0000_ffff_0000;
        #1 check("forced", whole, 64'h1);
        release whole;
        check_all;

        source[131] = 1'b1;
        check_all;
        rises = 0;
        repeat (3) begin
            source[131] = 1'b0;
            check_all;
            source[131] = 1'b1;
            check_all;
        end
        check("rises", rises, 3);

        if (failures == 0) $display("PASS port_slices");
        $finish;
    end
endmodule
