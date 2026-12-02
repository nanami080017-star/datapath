module \tc
  wire input 1 \use_first
  wire input 2 \inject
  wire width 4 input 3 \high
  wire width 8 input 4 \a
  wire width 8 input 5 \b
  wire width 8 input 6 \c
  wire width 4 \uh
  wire width 8 output 7 \y_mul
  wire width 8 \p_mul
  wire width 8 \q_mul
  wire width 8 output 8 \y_add
  wire width 8 \p_add
  wire width 8 \q_add
  wire width 8 output 9 \y_sub
  wire width 8 \p_sub
  wire width 8 \q_sub
  cell $mux \make_high_unknown
    parameter \WIDTH 4
    connect \A \high
    connect \B 4'xxxx
    connect \S \inject
    connect \Y \uh
  end
  cell $mul \big_mul
    parameter \A_WIDTH 12
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A { \uh \a }
    connect \B \b
    connect \Y \p_mul
  end
  cell $mul \small_mul
    parameter \A_WIDTH 8
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A \c
    connect \B \b
    connect \Y \q_mul
  end
  cell $mux \choose_mul
    parameter \WIDTH 8
    connect \A \q_mul
    connect \B \p_mul
    connect \S \use_first
    connect \Y \y_mul
  end
  cell $add \big_add
    parameter \A_WIDTH 12
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A { \uh \a }
    connect \B \b
    connect \Y \p_add
  end
  cell $add \small_add
    parameter \A_WIDTH 8
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A \c
    connect \B \b
    connect \Y \q_add
  end
  cell $mux \choose_add
    parameter \WIDTH 8
    connect \A \q_add
    connect \B \p_add
    connect \S \use_first
    connect \Y \y_add
  end
  cell $sub \big_sub
    parameter \A_WIDTH 12
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A { \uh \a }
    connect \B \b
    connect \Y \p_sub
  end
  cell $sub \small_sub
    parameter \A_WIDTH 8
    parameter \B_WIDTH 8
    parameter \Y_WIDTH 8
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    connect \A \c
    connect \B \b
    connect \Y \q_sub
  end
  cell $mux \choose_sub
    parameter \WIDTH 8
    connect \A \q_sub
    connect \B \p_sub
    connect \S \use_first
    connect \Y \y_sub
  end
end
