// SPDX-License-Identifier: GPL-3.0-or-later
// A synthetic active network of explicitly instantiated six-input LUTs.
`ifdef SYNTHESIS
(* blackbox *)
`endif
module LUT6 #(parameter [63:0] INIT = 64'h6c93936c96696996)
    (input I0, I1, I2, I3, I4, I5, output O);
`ifndef SYNTHESIS
    assign O = INIT[{I5,I4,I3,I2,I1,I0}];
`endif
endmodule

module network #(parameter integer WIDTH = 1024)
    (input logic clk, output logic [WIDTH-1:0] state);
    logic phase = 0;
    wire [WIDTH-1:0] next_state;
    initial state = {WIDTH/32{32'hd3a5819b}};
    for (genvar i = 0; i < WIDTH; i++) begin : cells
        (* keep *) LUT6 lut(.I0(state[i]), .I1(state[(i+1)%WIDTH]),
                          .I2(state[(i+2)%WIDTH]), .I3(state[(i+3)%WIDTH]),
                          .I4(state[(i+4)%WIDTH]), .I5(phase),
                          .O(next_state[i]));
    end
    always_ff @(posedge clk) state <= next_state;
    always_ff @(negedge clk) phase <= ~phase;
endmodule

`ifndef SYNTHESIS
module bench #(parameter integer WIDTH = 1024, parameter integer CYCLES = 20,
               parameter integer TRACE = 0);
    logic clk = 0;
    wire [WIDTH-1:0] state;
    network #(.WIDTH(WIDTH)) dut(.clk(clk), .state(state));
    always #5 clk = ~clk;

    // Every 32 cells start alike and so stay alike: the state of one such tile after CYCLES, worked
    // out on its own, is what every tile of the network must hold.
    function automatic [31:0] tile_after(input integer cycles);
        reg [63:0] lut;
        reg [31:0] previous;
        lut = 64'h6c93936c96696996;
        tile_after = 32'hd3a5819b;
        for (integer cycle = 0; cycle < cycles; cycle = cycle + 1) begin
            previous = tile_after;
            for (integer i = 0; i < 32; i = i + 1)
                tile_after[i] = lut[{cycle[0], previous[(i+4)%32], previous[(i+3)%32],
                                      previous[(i+2)%32], previous[(i+1)%32], previous[i]}];
        end
    endfunction

    initial begin
        repeat (CYCLES) begin
            @(negedge clk);
            if (TRACE != 0) $display("state=%08x", state[31:0]);
        end
        if (state !== {WIDTH/32{tile_after(CYCLES)}}) $fatal(1, "unexpected final state");
        $display("cells=%0d cycles=%0d ones=%0d", WIDTH, CYCLES, $countones(state));
        $finish;
    end
endmodule
`endif
