// Simultaneously observed functions use the same signed sum with opposite signs.
module partial_sum(input signed [5:0] a,b, input signed [12:0] c,d,e,f,g,h,
                   output signed [12:0] x,y,z, output [7:0] narrow,
                   output [12:0] truncation, observable);
    assign x = (a+c) - (b-d);
    assign y = (b+e) - (a-f);
    assign z = (g-b) + (h+a);
    wire signed [7:0] cn=c, dn=d;
    assign narrow = (a-dn)+(cn-b);
    wire [4:0] low = a-b;
    assign truncation = {8'b0,low} + c + d;
    assign observable = x ^ z;
endmodule

// Both residuals require arithmetic. An unrelated result and a bypass remain live.
module partial_select(input [11:0] a,b,c,d,e,f,g,h, raw, input [1:0] s,
                      output [11:0] y, observe);
    wire [11:0] p = (a+b)+(d+c);
    wire [11:0] q = (e+a)+(f+g);
    wire [11:0] r = (h+f)-c;
    assign y = s[1] ? (s[0] ? p : q) : raw;
    assign observe = r ^ h;
endmodule

module partial_unknown(input [7:0] a,b,c,d, input s, output [7:0] x,y);
    wire [7:0] maybe = s ? a : 8'bx;
    assign x = maybe+b+c;
    assign y = d+b+maybe;
endmodule

// The two selected results are mutually exclusive. The third result is always visible.
module partial_residual_binding(
    input signed [4:0] a,b, input signed [3:0] c,d,e,f,
    input signed [9:0] g,h,
    input s, input [9:0] bypass0, input [8:0] bypass1,
    output [9:0] y, output [8:0] z, output signed [9:0] outside
);
    wire signed [9:0] p = (a + c*d) + (b + d);
    wire signed [8:0] q = (e*f - a) + (f - b);
    assign y = s ? bypass0 : p;
    assign z = s ? q : bypass1;
    assign outside = (a+g)+(b+h);
endmodule

// The wide third branch remains in the binding group and never uses the common sum.
module partial_sum_full_group(
    input signed [1:0] a,b,c,d,e,f,g,h,j,k,l,m,
    input signed [3:0] u,v,
    input [1:0] s,
    input [3:0] bypass0, input [2:0] bypass1, input [4:0] bypass2,
    output [3:0] y, output [2:0] z, output [4:0] other,
    output signed [3:0] outside
);
    wire signed [3:0] p = (a + e*f) + (b+f) + (c+d);
    wire signed [2:0] q = (g*h - a) + (h-b) - (c+d);
    wire signed [4:0] unrelated = (j*k)+(l*m);
    assign y = s==0 ? p : bypass0;
    assign z = s==1 ? q : bypass1;
    assign other = s==2 ? unrelated : bypass2;
    assign outside = (u+a+c)+(v+b+d);
endmodule
