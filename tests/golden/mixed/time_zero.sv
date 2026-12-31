// SPDX-License-Identifier: GPL-3.0-or-later
//
// A model that keeps its inputs in variables an `always @(port)` alone assigns, as Altera's
// memories do: one that misses the event of time zero holds x for the whole run.
module sampler (
    a,
    v,
    c,
    edges,
    ad,
    vd,
    cd
);
    input a;
    input [1:0] v;
    input c;
    output reg [1:0] edges;
    output reg ad;
    output reg [1:0] vd;
    output reg cd;

    tri1 c;

    initial edges = 2'b00;
    always @(a) ad <= a;
    always @(v) vd <= v;
    always @(c) cd <= c;
    always @(posedge a) edges[1] = 1'b1;
    always @(negedge a) edges[0] = 1'b1;
endmodule
