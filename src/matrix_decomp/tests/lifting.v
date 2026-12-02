module lift_multi_consumers(
    input s, t, u,
    input signed [3:0] a, b, c,
    output signed [15:0] y0, y1, y2
);
    wire signed [15:0] p = a*b;
    wire signed [15:0] q = a*c;
    assign y0 = s ? p : q;
    assign y1 = t ? p : q;
    assign y2 = u ? p : q;
endmodule

module lift_preserve_bypass(
    input s, t, bypass,
    input signed [3:0] a, b, c, d,
    input signed [7:0] raw,
    output signed [7:0] y0, y1, product
);
    wire signed [7:0] p = a*b;
    wire signed [7:0] q = a*c;
    wire signed [7:0] r = a*d;
    assign y0 = bypass ? raw : s ? p : q;
    assign y1 = t ? p : r;
    assign product = p;
endmodule

module lift_preserve_singleton(
    input s,
    input signed [3:0] a, b,
    input signed [2:0] c,
    output signed [15:0] y, product
);
    wire signed [15:0] p = a*b;
    wire signed [15:0] q = a*c;
    assign y = s ? p : q;
    assign product = p;
endmodule

module lift_undefined_control(
    input select_undef, select_value,
    input [3:0] a, b, c,
    output [7:0] y
);
    wire s = select_undef ? 1'bx : select_value;
    wire [7:0] p = a*b;
    wire [7:0] q = a*c;
    assign y = s ? p : q;
endmodule
