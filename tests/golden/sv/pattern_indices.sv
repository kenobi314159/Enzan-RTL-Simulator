// SPDX-License-Identifier: GPL-3.0-or-later
//
// Assignment patterns with indices for keys, `'{2: a, default: b}`, over descending and ascending
// ranges, packed and unpacked: each value goes to the element its key names, in variables, in
// parameters, whose values are computed before the run, and in a port connection.

module child #(
    parameter logic [7:0] TABLE[2:0] = '{2: 8'h34, default: 8'hcd}
) (
    input logic [7:0] in[2:0],
    output logic [7:0] table_top, table_bottom, in_top, in_bottom
);
    assign table_top = TABLE[2];
    assign table_bottom = TABLE[0];
    assign in_top = in[2];
    assign in_bottom = in[0];
endmodule

module tb;
    typedef logic [7:0] bytes_t[2:0];
    localparam bytes_t ALL = bytes_t'{0: 8'h11, 1: 8'h22, 2: 8'h33};
    localparam logic [3:0] MASK = '{3: 1'b1, default: 1'b0};
    localparam logic [2:0][7:0] PACKED = '{2: 8'h34, default: 8'hcd};

    logic [7:0] value = 8'h34;
    logic [7:0] down[2:0], up[0:2], high[5:3], grid[1:0][0:1];
    logic [3:0] bits;
    logic [0:3] bits_up;
    logic [7:0] a, b, c, d, e, f, g, h;
    int failures = 0;

    child u_default (.in('{2: value, default: 8'hcd}), .table_top(a), .table_bottom(b),
                     .in_top(c), .in_bottom(d));
    child #(.TABLE('{0: 8'h99, default: 8'h01})) u_mapped (
        .in('{0: value, default: 8'h02}), .table_top(e), .table_bottom(f), .in_top(g),
        .in_bottom(h));

    function automatic void check(int line, logic [31:0] got, logic [31:0] expected);
        if (got !== expected) begin
            $display("FAIL: line %0d gives %h, not %h", line, got, expected);
            failures++;
        end
    endfunction

    initial begin
        down = '{2: value, default: 8'hcd};
        check(`__LINE__, {8'h0, down[2], down[1], down[0]}, 32'h0034cdcd);
        up = '{2: value, default: 8'hcd};
        check(`__LINE__, {8'h0, up[0], up[1], up[2]}, 32'h00cdcd34);
        high = '{5: 8'h01, 4: 8'h02, 3: 8'h03};
        check(`__LINE__, {8'h0, high[5], high[4], high[3]}, 32'h00010203);
        grid = '{1: '{0: 8'ha0, 1: 8'ha1}, 0: '{0: 8'hb0, default: 8'hb1}};
        check(`__LINE__, {grid[1][0], grid[1][1], grid[0][0], grid[0][1]}, 32'ha0a1b0b1);
        bits = '{3: 1'b1, default: 1'b0};
        check(`__LINE__, {28'h0, bits}, 32'h8);
        bits_up = '{3: 1'b1, default: 1'b0};
        check(`__LINE__, {28'h0, bits_up}, 32'h1);

        check(`__LINE__, {8'h0, ALL[2], ALL[1], ALL[0]}, 32'h00332211);
        check(`__LINE__, {28'h0, MASK}, 32'h8);
        check(`__LINE__, {8'h0, PACKED}, 32'h0034cdcd);
        #1;
        check(`__LINE__, {a, b, c, d}, 32'h34cd34cd);
        check(`__LINE__, {e, f, g, h}, 32'h01990234);

        if (failures == 0) $display("PASS pattern_indices");
        $finish;
    end
endmodule
