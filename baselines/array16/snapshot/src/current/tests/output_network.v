// Independent output requests can coincide or select different products.
module network_independent(input [5:0] a,b,c,d,e,f,g,h,i,j,k,l,
                          input [2:0] sx,sy, input [11:0] direct,
                          output [11:0] x,y,exposed);
    wire [11:0] p=a*b, q=c*d, r=e*f, u=g*h, v=i*j;
    assign exposed = k*l;
    wire [11:0] shared_branch = sx[0] ? p : q;
    wire [11:0] x0 = sx[1] ? shared_branch : (sx[0] ? r : u);
    wire [11:0] y0 = sy[1] ? shared_branch : (sy[0] ? q : v);
    assign x = sx[2] ? x0 : (sx[1] ? direct : v);
    assign y = sy[2] ? y0 : (sy[0] ? exposed : r);
endmodule

// A product observed at an additional consumer must stay available there.
module network_fanout(input [5:0] a,b,c,d, input s,
                      output [11:0] selected, operand, external_use);
    wire [11:0] p=a*b, q=c*d;
    assign selected = s ? p : q;
    assign operand = p;
    assign external_use = p ^ q;
endmodule

// The high half drives the low half through the same word mux. Each bit is acyclic.
module network_word_feedback(input [4:0] a,b,c,d,e,f,g,h,i,j, input s,t,u,
                             output [19:0] word, output [9:0] selected, external_use);
    wire [9:0] p=a*b, q=c*d, r=e*f, v=g*h, w=i*j;
    assign word = s ? {p, word[19:10]} : {q, q};
    assign selected = t ? (u ? p : r) : (u ? v : w);
    assign external_use = p ^ q;
endmodule
