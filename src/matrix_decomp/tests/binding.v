module disjoint_route(input s, t, u, input [15:0] a, b, c, k, output [15:0] y0, y1);
  wire [15:0] p = a + b;
  wire [15:0] q = c + a;
  assign y0 = t ? (s ? p : k) : k;
  assign y1 = u ? (!s ? q : k) : k;
endmodule

module undefined_control(input pi, other, input [7:0] a, b, c, d, output [7:0] y);
  wire s = pi ? 1'bx : other;
  assign y = s ? a * b : c * d;
endmodule
