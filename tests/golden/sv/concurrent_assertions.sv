// SPDX-License-Identifier: GPL-3.0-or-later
//
// Concurrent assertions (IEEE 1800 section 16): overlapped and non-overlapped implication,
// sequences of booleans joined by fixed delays and repeated, `not`, a property with no implication, a
// named property with arguments and a named sequence, `disable iff` ending attempts in flight,
// the sampled value functions, a default clocking block, `cover` and `assume`, an action block,
// which runs after the time slot's non-blocking assignments, and a tick in the first time slot.
// Each assertion counts its passes and failures in its action blocks, a vacuous success among the
// passes, and the counts are checked at the end. The signals change at each falling edge from the
// vectors below, so that each rising edge samples one column of them.

module tb;
    localparam int Ticks = 16;
    localparam logic [Ticks-1:0] A   = 16'b0001_1100_1001_1010;
    localparam logic [Ticks-1:0] B   = 16'b0011_1001_1110_1100;
    localparam logic [Ticks-1:0] C   = 16'b0110_0011_0101_1000;
    localparam logic [Ticks-1:0] Rst = 16'b0000_0000_1100_0000;

    logic clk = 0, a = 0, b = 0, c = 0, rst = 0;
    int   tick_count = 0;
    int   seen = -1;
    int   errors = 0;

    always #5 clk = ~clk;
    always_ff @(posedge clk) tick_count <= tick_count + 1;

    // Column i of the vectors, the least significant first, is what the i-th rising edge samples.
    initial begin
        for (int i = 0; i < Ticks; i++) begin
            a = A[i];
            b = B[i];
            c = C[i];
            rst = Rst[i];
            @(negedge clk);
        end
    end

    int pass[12], fail[12];

    property implies_next(x, y);
        @(posedge clk) x |=> y;
    endproperty

    sequence b_then_c;
        b ##1 c;
    endsequence

    a0: assert property (@(posedge clk) a |-> b) pass[0]++; else fail[0]++;
    a1: assert property (implies_next(a, b)) pass[1]++; else fail[1]++;
    a2: assert property (@(posedge clk) a ##2 b |-> c) pass[2]++; else fail[2]++;
    a3: assert property (@(posedge clk) a |-> ##1 b_then_c) pass[3]++; else fail[3]++;
    a4: assert property (@(posedge clk) disable iff (rst) a |=> ##1 b) pass[4]++; else fail[4]++;
    a5: assert property (@(posedge clk) $rose(a) |-> b) pass[5]++; else fail[5]++;
    a6: assert property (@(posedge clk) $fell(b) |-> $stable(c)) pass[6]++; else fail[6]++;
    a7: assert property (@(posedge clk) c |-> $past(a, 2) == b) pass[7]++; else fail[7]++;
    a8: assert property (@(posedge clk) b[*3] |=> c) pass[8]++; else fail[8]++;
    a9: assert property (@(posedge clk) !(a && c)) pass[9]++; else fail[9]++;

    default clocking ticks @(posedge clk);
    endclocking

    c10: cover property (a ##1 b) pass[10]++;
    m11: assume property ($changed(a) |-> !c) pass[11]++; else fail[11]++;

    // `not` turns over a consequent, a sequence and an implication, whose vacuous success is then a
    // failure, each the mirror of an assertion above.
    int not_pass[6], not_fail[6];
    n0: assert property (a |-> not b) not_pass[0]++; else not_fail[0]++;
    n1: assert property (a |=> not b) not_pass[1]++; else not_fail[1]++;
    n2: assert property (not (a ##1 b)) not_pass[2]++; else not_fail[2]++;
    n3: assert property (not (a |-> b)) not_pass[3]++; else not_fail[3]++;
    n4: assert property (not (not implies_next(a, b))) not_pass[4]++; else not_fail[4]++;
    n5: cover property (a |-> not b) not_pass[5]++;

    // A failing action block sees what the slot's non-blocking assignments wrote.
    a12: assert property (a |-> c) else if (seen < 0) seen = tick_count;

    // An edge in the first time slot is a tick, as it is for a procedure waiting on the clock,
    // and its boolean reads the value the run began with: `ready` is 1 from its declaration,
    // though the slot sets it to 0 before the assertion runs.
    logic first_clk, ready = 1'b1;
    int   first_pass = 0, first_fail = 0;
    initial begin
        first_clk = 1;
        ready = 0;
    end
    a13: assert property (@(posedge first_clk) ready) first_pass++; else first_fail++;

    initial begin
        static int expected_pass[12] = '{13, 15, 14, 14, 12, 14, 16, 13, 16, 14, 6, 13};
        static int expected_fail[12] = '{3, 1, 2, 2, 1, 2, 0, 3, 0, 2, 0, 3};
        static int expected_not_pass[6] = '{12, 10, 10, 3, 15, 3};
        static int expected_not_fail[6] = '{4, 6, 6, 13, 1, 0};
        repeat (Ticks) @(posedge clk);
        #1;
        for (int i = 0; i < 6; i++) begin
            if (not_pass[i] != expected_not_pass[i] || not_fail[i] != expected_not_fail[i]) begin
                $display("FAIL not %0d: %0d passes and %0d failures, expected %0d and %0d", i,
                         not_pass[i], not_fail[i], expected_not_pass[i], expected_not_fail[i]);
                errors++;
            end
        end
        for (int i = 0; i < 12; i++) begin
            if (pass[i] != expected_pass[i] || (i != 10 && fail[i] != expected_fail[i])) begin
                $display("FAIL assertion %0d: %0d passes and %0d failures, expected %0d and %0d",
                         i, pass[i], fail[i], expected_pass[i], expected_fail[i]);
                errors++;
            end
        end
        if (first_pass != 1 || first_fail != 0) begin
            $display("FAIL the first slot's tick: %0d passes and %0d failures, expected 1 and 0",
                     first_pass, first_fail);
            errors++;
        end
        if (seen != 2) begin
            $display("FAIL the first failing action block saw tick_count %0d, expected 2", seen);
            errors++;
        end
        if (errors == 0) $display("PASS concurrent_assertions");
        $finish;
    end
endmodule
