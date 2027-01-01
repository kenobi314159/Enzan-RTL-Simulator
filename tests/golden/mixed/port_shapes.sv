// SPDX-License-Identifier: GPL-3.0-or-later
//
// Arrays connected to VHDL ports (port_shapes.vhd) that hold as many bits in another shape, which
// the standard does not allow and is accepted with a warning: the left element goes to the left
// one, as Vivado's simulator connects them.
`timescale 1ns / 1ps

module tb;
    typedef struct {
        logic [1:0] kind;
        logic       flags[3:0];
    } header_t;

    // The same entity and values with a vector, unpacked bits and a structure.
    logic [5:0] vector_in = 6'b110100, vector_out;
    logic       bits_in[5:0] = '{1, 1, 0, 1, 0, 0}, bits_out[5:0];
    header_t    header_in = '{2'b10, '{0, 1, 1, 1}}, header_out;
    invert u_vector (.Din(vector_in), .Dout(vector_out));
    invert u_bits (.Din(bits_in), .Dout(bits_out));
    invert u_header (header_in, header_out);

    // Nibbles for bytes, through names of the ports' own, and bytes as they are.
    logic [3:0] nibbles[2:0][1:0], reversed[2:0][1:0];
    logic [7:0] bytes[2:0], Dout[2:0];
    if (1) begin : named
        logic [3:0] Din[2:0][1:0];
        assign Din = nibbles;
        reverse u (.Din, .Dout(reversed));
    end
    reverse u_bytes (.Din(bytes), .Dout);

    // Patterns, which have no type but the port's.
    logic [7:0] patterned[2:0], defaulted[2:0];
    reverse u_pattern (.Din('{bytes[0], 8'hab, bytes[2]}), .Dout(patterned));
    reverse u_default (.Din(('{2: bytes[1], default: 8'hcd})), .Dout(defaulted));

    initial begin
        nibbles = '{'{1, 2}, '{3, 4}, '{5, 6}};
        bytes = '{8'h12, 8'h34, 8'h56};
        #1;
        if (vector_out === 6'b001011 && bits_out[5] === 0 && bits_out[3] === 1
            && bits_out[2] === 0 && bits_out[0] === 1
            && header_out.kind === 2'b01 && header_out.flags[3] === 1 && header_out.flags[0] === 0
            && reversed[2][1] === 4'h5 && reversed[2][0] === 4'h6 && reversed[1][1] === 4'h3
            && reversed[0][0] === 4'h2 && Dout[2] === 8'h56 && Dout[0] === 8'h12
            && patterned[2] === 8'h12 && patterned[1] === 8'hab && patterned[0] === 8'h56
            && defaulted[2] === 8'hcd && defaulted[0] === 8'h34)
            $display("PASS port_shapes");
        else
            $display("FAIL port_shapes %p %p %p %p %p %p", bits_out, header_out, reversed, Dout,
                     patterned, defaulted);
        $finish;
    end
endmodule
