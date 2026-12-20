#include "grammars/flex.hpp"
#include "grammars/productions.hpp"

namespace ct::documents {
// Lex/Flex patterns have two sections. The production-based languages
// share local resolution but keep dialect-specific declaration syntax.
void grammar_formats(const File& file,Output& out,View provider) {
    using namespace formats;
    if (provider=="native-flex") flex(file,out);
    else if (provider=="native-peg") Productions(file,out,Dialect::peg).run();
    else if (provider=="native-lark") Productions(file,out,Dialect::lark).run();
    else if (provider=="native-ebnf") Productions(file,out,Dialect::ebnf).run();
    else throw Invalid{};
}
}
