module conditional_factor(
    input [3:0] a, b, c, input s,
    output [8:0] y, q
);
    wire [8:0] ab = a*b;
    wire [8:0] ac = c*a;
    assign y = s ? ac+ab : ab-ac;
    assign q = s ? b+c : b-c;
endmodule

module signed_factor(
    input signed [3:0] a, input signed [4:0] b, c,
    output signed [9:0] y
);
    wire signed [8:0] ab = a*b;
    wire signed [8:0] ac = c*a;
    assign y = ab+ac;
endmodule

module unsigned_exact_factor(
    input [3:0] a, input [4:0] b, c,
    output [10:0] y
);
    wire [8:0] ab = a*b;
    wire [8:0] ac = c*a;
    assign y = ab-ac;
endmodule

module truncated_no_factor(
    input [3:0] a, b, c,
    output [7:0] y
);
    wire [3:0] ab = a*b;
    wire [3:0] ac = c*a;
    assign y = ab+ac;
endmodule

module truncated_modulo_factor(
    input [4:0] a, b, c,
    output [5:0] y
);
    wire [7:0] ab = a*b;
    wire [7:0] ac = c*a;
    assign y = ab[5:0]-ac[5:0];
endmodule

module external_use_factor(
    input [3:0] a, b, c,
    output [7:0] y, ab
);
    assign ab = a*b;
    wire [7:0] ac = c*a;
    assign y = ab+ac;
endmodule

module negative_gain_no_factor(
    input [3:0] a, b, c,
    output [7:0] y, ab, ac
);
    assign ab = a*b;
    assign ac = c*a;
    assign y = ab+ac;
endmodule

module reverse_sub_factor(
    input [3:0] a, b, c, input s,
    output [7:0] y, q
);
    wire [7:0] ab = a*b;
    wire [7:0] ac = c*a;
    assign y = s ? ab+ac : ac-ab;
    assign q = s ? c+b : c-b;
endmodule

module binding_dependency(
    input [3:0] a,b,c,d, input select_first,
    input [7:0] fallback, bias,
    output [7:0] first, second
);
    assign first = select_first ? a*b : fallback;
    wire [7:0] check_word = first + bias;
    assign second = select_first ? 8'd0 : check_word == 8'd0 ? a*c : a*d;
endmodule

module partial_external_use_factor(
    input [3:0] a, b, c,
    output [7:0] y, ab,
    output [4:0] q
);
    assign ab = a*b;
    wire [7:0] ac = c*a;
    assign y = ab+ac;
    assign q = b+c;
endmodule

module conditional_fresh_factor(
    input [3:0] a, b, c, input s,
    output [9:0] y
);
    wire [7:0] ab = a*b;
    wire [7:0] ac = c*a;
    assign y = s ? ab+ac : ab-ac;
endmodule

module unsigned_view_no_factor(
    input signed [3:0] a, input signed [4:0] b, c,
    output [10:0] y
);
    wire signed [8:0] ab = a*b;
    wire signed [8:0] ac = c*a;
    assign y = $unsigned(ab)+$unsigned(ac);
endmodule

module mixed_sign_factor(
    input signed [3:0] a, input [4:0] b, input signed [4:0] c,
    output signed [9:0] y
);
    wire signed [9:0] ab = a*b;
    wire signed [9:0] ac = $signed({1'b0, a})*c;
    assign y = ab+ac;
endmodule

module mixed_sign_no_factor(
    input signed [3:0] a, input [4:0] b, input signed [4:0] c,
    output signed [9:0] y
);
    wire signed [9:0] ab = a*b;
    wire signed [9:0] ac = a*c;
    assign y = ab+ac;
endmodule

module two_factored_rows(
    input [3:0] a, d, b, c,
    output [7:0] y, z
);
    assign y = a*b+a*c;
    assign z = d*b+d*c;
endmodule

module joint_three_routes(
    input [3:0] a, b, c, input [1:0] s,
    output reg [4:0] y
);
    wire [4:0] ab = a*b;
    wire [4:0] ac = a*c;
    always @* begin
        case (s)
          2'b00: y = ab;
          2'b01: y = ac;
          2'b10: y = ab-ac;
          default: y = 5'd0;
        endcase
    end
endmodule

module joint_independent_side(
    input [3:0] a, b, c, input s, t,
    output [4:0] y, q
);
    wire [4:0] ab = a*b;
    wire [4:0] ac = a*c;
    assign y = s ? ab+ac : ab;
    assign q = t ? ac : 5'd0;
endmodule

module joint_overlapping_side(
    input [3:0] a, b, c, input s, t, u,
    output [4:0] y, q, r
);
    wire [4:0] ab = a*b;
    wire [4:0] ac = a*c;
    assign y = s ? ab+ac : ab;
    assign q = t ? ac : 5'd0;
    assign r = u ? ab : 5'd0;
endmodule

module undef_product_high(
    input sel, input [3:0] hi, lo, b, c,
    output [3:0] y
);
    wire [7:0] a = {sel ? 4'bxxxx : hi, lo};
    wire [7:0] p = a*b;
    wire [7:0] q = a*c;
    assign y = p[3:0] + q[3:0];
endmodule

module undef_reused_sum_high(
    input sel, input [3:0] hi, a, b, c,
    output [3:0] y,
    output [7:0] extra
);
    wire [3:0] p = a*b;
    wire [3:0] q = a*c;
    assign y = p+q;
    assign extra = {sel ? 4'bxxxx : hi, b} + {4'b0000, c};
endmodule

module undef_reused_mux_high(
    input sel, alt, input [3:0] hi, a, b, c,
    output [3:0] y,
    output [7:0] extra
);
    wire [3:0] p = a*b;
    wire [3:0] q = a*c;
    assign y = alt ? p+q : p-q;
    wire [7:0] wide_b = {sel ? 4'bxxxx : hi, b};
    assign extra = alt ? wide_b+{4'b0000, c} : wide_b-{4'b0000, c};
endmodule

module product_joint_fanout(
    input x, y, bypass_0, bypass_1,
    input [2:0] a, b, c, d, e, f, g, h, i, j,
    output [11:0] out_0, out_1, tap
);
    wire [11:0] common_product = a*b*c*d;
    wire [11:0] product_0 = e*f*c*d;
    wire [11:0] product_1 = g*h*c*d;
    wire [11:0] visible_product = i*j*c*d;
    assign out_0 = x ? common_product : (bypass_0 ? visible_product : product_0);
    assign out_1 = y ? product_1 : (bypass_1 ? visible_product : common_product);
    assign tap = visible_product;
endmodule

module product_pair_joint_fanout(
    input x, y, u, s, t,
    input [6:0] a, b, c, d, e, f,
    output [13:0] out_0, out_1, tap
);
    wire [13:0] product_0 = a*b;
    wire [13:0] product_1 = a*c;
    wire [13:0] product_2 = a*d;
    wire [13:0] visible_product = e*f;
    assign out_0 = x ? product_0 : (y ? product_1 : (u ? visible_product : product_2));
    assign out_1 = s ? product_2 : (t ? product_0 : product_1);
    assign tap = visible_product;
endmodule
