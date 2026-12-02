// out_narrow observes q even when a different affine row is active.
// The signed and unsigned uses of q require different extensions.
module affine_typed(
    input [1:0] s,
    input signed [2:0] a, b, c, d,
    input [2:0] u,
    output [5:0] y,
    output [2:0] out_narrow
);
    wire signed [2:0] q = a + b;
    wire [5:0] sq = {{3{q[2]}}, q};
    wire [5:0] zq = {3'b0, q};
    wire [5:0] sa = {{3{a[2]}}, a};
    wire [5:0] sb = {{3{b[2]}}, b};
    wire [5:0] sc = {{3{c[2]}}, c};
    wire [5:0] sd = {{3{d[2]}}, d};
    wire [5:0] zu = {3'b0, u};
    wire [5:0] r0 = sq + sc - sd + zu;
    wire [5:0] r1 = zq + sc + sc - zu;
    wire [5:0] r2 = sa - sb + sd + zu;
    wire [5:0] r3 = sb + sc - zu;
    assign out_narrow = q;
    assign y = s[1] ? (s[0] ? r3 : r2) : (s[0] ? r1 : r0);
endmodule

// wide and short sums may be shared only on disjoint observations. z can
// simultaneously request another result, and widening narrow preserves its sign.
module affine_fanout(
    input s, t,
    input signed [2:0] a, b, c, d, e, f,
    output [5:0] y, z
);
    wire signed [3:0] narrow = (a + b) - c;
    wire signed [5:0] wide = (d + e) + f;
    wire signed [5:0] other = (a + e) - f;
    assign y = s ? wide : {{2{narrow[3]}}, narrow};
    assign z = t ? other : {{2{narrow[3]}}, narrow};
endmodule

// The narrow result is sign-extended after its modulo-four-bit sum is observed.
module affine_mixed_roots(
    input s,
    input signed [2:0] a, b, c, d, e, f,
    output [5:0] y
);
    wire signed [3:0] narrow = ((a + b) + c) - d + e;
    wire signed [5:0] wide = ((a + b) + c) - d + f;
    assign y = s ? wide : {{2{narrow[3]}}, narrow};
endmodule
