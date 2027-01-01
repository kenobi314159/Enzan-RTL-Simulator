// SPDX-License-Identifier: GPL-3.0-or-later
//
// How an operand is extended to the width of the expression it is in. One unsigned operand makes
// the whole expression unsigned, and a signed operand is then extended with zeros rather than its
// sign (IEEE 1800 section 11.8.2); where every operand is signed it is extended by its sign, and
// so is the whole right-hand side of an assignment. An operand that decides its own width, as a
// shift's amount or a concatenation's part, has no say. The case checks itself.

module tb;
    reg         [7:0]  u;
    reg  signed [7:0]  s;
    reg  signed [7:0]  t;
    reg                select;
    reg         [15:0] w;
    reg  signed [15:0] sw;
    wire        [15:0] added = u + s;
    wire        [15:0] added_signed = t + s;
    integer            failures;

    task check(input [8*16-1:0] name, input [15:0] got, input [15:0] expected);
        if (got !== expected) begin
            $display("FAIL %0s: %h, not %h", name, got, expected);
            failures = failures + 1;
        end
    endtask

    initial begin
        failures = 0;
        u = 8'd1;
        s = -8'sd2;
        t = 8'sd3;
        select = 1'b1;
        #1;

        check("net", added, 16'h00ff);
        check("signed net", added_signed, 16'h0001);

        w = u + s;
        check("add", w, 16'h00ff);
        w = u - s;
        check("subtract", w, 16'hff03);
        w = u * s;
        check("multiply", w, 16'h00fe);
        w = s / u;
        check("divide", w, 16'h00fe);
        w = s | u;
        check("or", w, 16'h00ff);
        w = ~s & {8'hff, u};
        check("invert", w, 16'hff01);
        w = -s + u;
        check("negate", w, 16'hff03);
        w = (t + s) + u;
        check("nested", w, 16'h0102);

        // The arms of a conditional are operands of it, and what selects is not.
        w = select ? s : u;
        check("arm", w, 16'h00fe);
        w = (u == 8'd1) ? s : t;
        check("signed arm", w, 16'hfffe);

        // A signed target changes nothing about its source.
        sw = u + s;
        check("signed target", sw, 16'h00ff);

        // The operands of a comparison are of one type of their own.
        check("equal", {15'd0, s == 16'h00fe}, 16'd1);
        check("less", {15'd0, s < 16'h0100}, 16'd1);
        check("signed less", {15'd0, s < 16'sh0100}, 16'd1);
        check("signed above", {15'd0, s > 16'sh0000}, 16'd0);

        // A shift's amount is not part of the expression's type, but what is shifted is.
        w = s >>> u;
        check("shift", w, 16'hffff);
        w = (s >>> 1) + u;
        check("unsigned shift", w, 16'h0080);

        // Every operand signed, and a right-hand side that is an operand alone.
        w = t + s;
        check("signed add", w, 16'h0001);
        w = s * t;
        check("signed multiply", w, 16'hfffa);
        w = s;
        check("assign", w, 16'hfffe);
        w = $signed(u) + s;
        check("cast", w, 16'hffff);
        w = $unsigned(s) + t;
        check("cast away", w, 16'h0101);

        // An unknown sign is not copied up either.
        s = 8'bx0000001;
        w = s | u;
        check("unknown", w, 16'b00000000x0000001);
        w = s;
        check("unknown sign", w, 16'bxxxxxxxxx0000001);

        if (failures == 0) $display("PASS mixed_signs");
        $finish;
    end
endmodule
