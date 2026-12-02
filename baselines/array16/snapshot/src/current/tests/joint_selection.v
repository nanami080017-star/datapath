module joint_separate(input [3:0] a,b,c,d,e,f,g,h, input s,t,
                      output [7:0] y,z);
    wire [7:0] p=a*b, q=c*d, r=e*f, u=g*h;
    assign y = s ? (p ^ 8'h19) : (q ^ 8'h5a);
    assign z = t ? (r ^ 8'hc7) : (u ^ 8'h31);
endmodule

module joint_crossed(input [3:0] a,b,c,d,e,f, input s, output [7:0] y,z);
    wire [7:0] x=a*b, v=d*e, left=x*c, right=v*f;
    assign y = s ? (left ^ 8'h37) : (right ^ 8'hb1);
    assign z = s ? (x ^ 8'h79) : (v ^ 8'h52);
endmodule

module joint_fanout(input [3:0] a,b,c,d,e,f, input s,t, output [7:0] y,z);
    wire [7:0] p=a*b, q=c*d, r=e*f;
    assign y = s ? p : q;
    assign z = t ? p : r;
endmodule
