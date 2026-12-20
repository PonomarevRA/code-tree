#pragma once
#include "symbols.hpp"

namespace ct::lisp {
using namespace symbols;
enum class Kind { atom,string,literal,list,vector,quote,quasiquote,unquote,syntax };
// Borrow lexemes from the validated file. The index after an entire datum
// is also the index of its next sibling, including for abbreviation forms.
struct Datum { View text; Pos pos; Kind kind; Id end; };
using Tree=std::vector<Datum>;
Tree read(View source);
}
