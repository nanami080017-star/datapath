module booth32 (
    input  [31:0] x,
    input  [31:0] b,
    output [63:0] p
);
    wire [33:0] x1 = {2'b0, x};
    wire [33:0] x2 = x1 << 1;
    wire [33:0] triple = x1 + x2;
    wire [33:0] x4 = x1 << 2;
    wire [33:0] extended_b = {1'b0, b, 1'b0};

    wire [63:0] rows [0:10];
    wire [9:0] neg;
    genvar g;
    generate for (g = 0; g < 11; g = g + 1) begin : booth
        wire [3:0] window = extended_b[3*g +: 4];
        wire odd = window[0] ^ window[1];
        wire mixed = window[2] ^ window[3];
        wire one = ~mixed & odd;
        wire two = ~odd & (window[0] ^ window[2]);
        wire three = mixed & odd;
        wire four = mixed & ~odd & (window[0] ^ window[3]);
        wire [33:0] magnitude = ({34{one}} & x1) |
                                ({34{two}} & x2) |
                                ({34{three}} & triple) |
                                ({34{four}} & x4);
        if (g < 10) begin : signed_digit
            wire [33:0] complemented = magnitude ^ {34{window[3]}};
            assign neg[g] = window[3];
            // The upper guard and the low correction add 2**34 to this signed digit.
            assign rows[g] = {{(29-3*g){1'b0}}, ~window[3], complemented, {(3*g){1'b0}}};
        end else begin : unsigned_digit
            assign rows[g] = {magnitude, 30'b0};
        end
    end endgenerate

    wire [63:0] heap_row00 = rows[0];
    wire [63:0] heap_row01 = rows[1];
    wire [63:0] heap_row02 = rows[2];
    wire [63:0] heap_row03 = rows[3];
    wire [63:0] heap_row04 = rows[4];
    wire [63:0] heap_row05 = rows[5];
    wire [63:0] heap_row06 = rows[6];
    wire [63:0] heap_row07 = rows[7];
    wire [63:0] heap_row08 = rows[8];
    wire [63:0] heap_row09 = rows[9];
    wire [63:0] heap_row10 = rows[10];
    wire [63:0] heap_fix = {36'b0, neg[9], 2'b00, neg[8], 2'b00,
                            neg[7], 2'b00, neg[6], 2'b00, neg[5], 2'b00, neg[4], 2'b00,
                            neg[3], 2'b00, neg[2], 2'b00, neg[1], 2'b00, neg[0]};
    localparam [63:0] K = 64'hdb6db6dc00000000;
    assign p = heap_row00 + heap_row01 + heap_row02 + heap_row03 + heap_row04 +
               heap_row05 + heap_row06 + heap_row07 + heap_row08 + heap_row09 +
               heap_row10 + heap_fix + K;
endmodule
