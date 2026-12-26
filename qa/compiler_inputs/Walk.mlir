module {
  func.func @leaf(%n: i32) -> i32 {
    %one = arith.constant 1 : i32
    %y = arith.subi %n, %one : i32
    return %y : i32
  }
  func.func @walk(%n: i32) -> i32 {
    cf.br ^loop(%n : i32)
  ^loop(%i: i32):
    %x = func.call @leaf(%i) : (i32) -> i32
    %zero = arith.constant 0 : i32
    %cond = arith.cmpi sgt, %x, %zero : i32
    cf.cond_br %cond, ^loop(%x : i32), ^done
  ^done:
    return %x : i32
  }
}
