module small_sum(input [4:0] a, b, c, input s, output [4:0] y);
    wire [4:0] p = a + b, q = a + c;
    assign y = s ? p : q;
endmodule

module cross_signed(input signed [2:0] a, input signed [12:0] b,
                    input signed [11:0] c, input signed [4:0] d,
                    input s, output signed [12:0] y);
    wire signed [12:0] p = a * b, q = c * d;
    assign y = s ? p : q;
endmodule

module joint_lift_only(input [5:0] a, b, c, d, e, f,
                       input s, t, output [5:0] x, y);
    wire [5:0] p = a * b, q = c * d, r = e * f;
    assign x = s ? p : q;
    assign y = t ? q : r;
endmodule

module third_branch(input [4:0] a, b, c, d, e, f,
                    input s, t, output [9:0] y);
    wire [9:0] p = a * b, q = c * d, r = e * f;
    assign y = t ? r : (s ? p : q);
endmodule

module observed_product(input [4:0] a, b, c, d, e, f,
                        input s, t, output [9:0] y, tap);
    wire [9:0] p = a * b, q = c * d, r = e * f;
    assign y = t ? r : (s ? p : q);
    assign tap = p;
endmodule

module parallel_select(input [4:0] a, b, c, d, e, f,
                       input [1:0] s, input [9:0] other,
                       output reg [9:0] y);
    wire [9:0] p = a * b, q = c * d, r = e * f;
    always @*
        case (s)
            2'd0: y = p;
            2'd1: y = q;
            2'd2: y = r;
            default: y = other;
        endcase
endmodule

module identity_arm(input [4:0] a, b, input s, output [4:0] y);
    assign y = s ? a : (a + b);
endmodule

module multiply_control(input [2:0] g, h, j, input s,
                        input [7:0] a, b, c, d, output [7:0] y);
    wire [5:0] first_product = g * h;
    wire [5:0] second_product = first_product[5:3] * j;
    wire select_bit = second_product[4] ^ s;
    assign y = select_bit ? (a + b) : (c + d);
endmodule

module asymmetric_lift(input [3:0] a, b, c, d, e, f, g, input s, output [3:0] y);
    wire [3:0] p = a + b;
    wire [3:0] q = c + d + e + f + g;
    assign y = s ? q : p;
endmodule
