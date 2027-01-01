// SPDX-License-Identifier: GPL-3.0-or-later
//
// A SystemVerilog testbench around two instances of a VHDL decoder (array_generics.vhd), one with
// every generic but the number of ports at its default, and one whose array generics unpacked
// arrays set, each array's left element being the VHDL array's left one.
`timescale 1ns / 1ps

package decoder_values;
    parameter int PORTS = 4;
    parameter logic USED[PORTS-1:0] = '{1, 0, 1, 1};
    parameter logic [7:0] BASES[PORTS] = '{8'h10, 8'h50, 8'h60, 8'ha0};
    parameter int WEIGHTS[3] = '{3, -1, 4};
    parameter int OFFSETS[2] = '{7, -8};
    parameter logic [3:0] OPEN_BASES[3] = '{4'h1, 4'bz0x1, 4'h7};
    parameter string NAMES[2] = '{"a,b", "}\"{"};
endpackage

module tb;
    import decoder_values::*;

    logic [7:0] address = 8'h00;

    logic [2:0] plainHit;
    logic [5:0] plainRoom;
    logic [23:0] plainName;
    logic plainLow;
    int plainWeight, plainOffset, plainLast;

    logic [PORTS-1:0] setHit;
    logic [7:0] setRoom;
    logic [23:0] setName;
    logic [11:0] setLow;
    int setWeight, setOffset, setLast;

    decoder #(.Ports(3)) u_plain (
        .Address(address), .Hit(plainHit), .Room(plainRoom), .Weight(plainWeight),
        .Offset(plainOffset), .Low(plainLow), .Name(plainName), .Last(plainLast));
    decoder #(.Ports(PORTS), .Used(USED), .Bases(BASES), .Mask(8'hf0), .Weights(WEIGHTS),
              .Offsets(OFFSETS), .Open_Bases(OPEN_BASES), .Names(NAMES)) u_set (
        .Address(address), .Hit(setHit), .Room(setRoom), .Weight(setWeight), .Offset(setOffset),
        .Low(setLow), .Name(setName), .Last(setLast));

    int failures = 0;

    task automatic check(input logic [7:0] at, input logic [2:0] plain,
                         input logic [PORTS-1:0] set);
        address = at;
        #1;
        if (plainHit !== plain || setHit !== set) begin
            $display("%h: hit %b and %b, not %b and %b", at, plainHit, setHit, plain, set);
            failures++;
        end
    endtask

    initial begin
        check(8'h00, 3'b001, 4'b0000);
        check(8'h10, 3'b010, 4'b0001);
        check(8'h20, 3'b100, 4'b0000);
        check(8'h1f, 3'b000, 4'b0001);
        check(8'h53, 3'b000, 4'b0010);
        check(8'h60, 3'b000, 4'b0000);
        check(8'haa, 3'b000, 4'b1000);

        $display("%b %b", plainRoom, setRoom);
        $display("weights %0d %0d", plainWeight, setWeight);
        $display("offsets %0d %0d", plainOffset, setOffset);
        $display("low %b %b", plainLow, setLow);
        $display("names %s %s", plainName, setName);
        $display("last %0d %0d", plainLast, setLast);
        if (plainRoom !== 6'b111111 || setRoom !== 8'hff) failures++;
        if (plainWeight != 12 || setWeight != 294) failures++;
        if (plainOffset != 1 || setOffset != -798) failures++;
        if (plainLow !== 1'b0 || setLow !== 12'b0111_z0x1_0001) failures++;
        if (plainName !== "two" || setName !== "}\"{") failures++;
        if (plainLast != 9 || setLast != 9) failures++;

        if (failures == 0) $display("PASS array_generics");
        else $display("FAIL array_generics");
        $finish;
    end
endmodule
