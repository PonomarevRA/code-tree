#pragma once
#include <string_view>

namespace ct::scripts::perl {
using Text=std::string_view;

// Only a term can start a bare match. A slash after a value or a postfix
// increment stays arithmetic, including the two slashes of defined-or.
inline bool match_position(Text prev,Text before) {
    if (prev.empty()) return true;
    if ((prev=="+" || prev=="-") && prev==before) return false;
    if (prev.size()==1 && Text("=~!(:,;[{?&|+*-").find(prev[0])!=Text::npos) return true;
    if (prev==">" && before=="=") return true;
    if (before=="$" || before=="$#" || before=="@" || before=="->" || before=="::") return false;
    return prev=="if" || prev=="unless" || prev=="return" || prev=="while" ||
           prev=="split" || prev=="grep" || prev=="map" || prev=="and" || prev=="or";
}

// Locate the closing delimiter without interpreting the expression. Paired
// delimiters nest. The second part of s/a/b/ starts after the shared slash.
inline size_t part(Text text,size_t pos,char open,bool shared=false) {
    size_t pair=Text("([{<").find(open);
    char close=pair==Text::npos ? open : Text(")]}>")[pair];
    size_t depth=1;
    if (!shared) ++pos;
    while (pos<text.size()) {
        char c=text[pos++];
        if (c==close) {
            if (!--depth) return pos;
        } else if (c=='\\') ++pos;
        else if (c==open) ++depth;
    }
    return Text::npos;
}

// A trailing /s or /m is a flag, not the start of another operator.
inline size_t modifiers(Text text,size_t end) {
    while (end<text.size() && Text("msixpodualngcer").find(text[end])!=Text::npos) ++end;
    return end;
}

// Return the number of bytes following a quote-like operator, zero for an
// ordinary word or npos for an unterminated literal. Do not consume a hash
// key, variable, qualified method or declaration named like an operator.
inline size_t quoted(Text op,Text tail,Text prev,Text before) {
    bool replace=op=="s" || op=="tr" || op=="y";
    if (!replace && op!="q" && op!="qq" && op!="qw" && op!="qx" && op!="qr" && op!="m") return 0;
    if (prev=="$" || prev=="$#" || prev=="@" || prev=="%" || (prev=="&" && before!="&") || prev=="->" ||
        prev=="-" || prev=="::" || prev=="sub" || prev=="package") return 0;
    size_t pos=tail.find_first_not_of(" \t");
    if (pos==Text::npos || tail.substr(pos).starts_with("=>")) return 0;
    char open=tail[pos];
    if (open<=' ' || open>='\x7f' || (open>='a' && open<='z') ||
        (open>='A' && open<='Z') || (open>='0' && open<='9') || open=='_') return 0;
    if ((open=='#' && pos) || (open=='}' && prev=="{")) return 0;
    size_t end=part(tail,pos,open);
    if (op=="qr" || op=="m") return modifiers(tail,end);
    if (!replace || end==Text::npos) return end;
    if (Text("([{<").find(open)==Text::npos) return modifiers(tail,part(tail,end,open,true));
    size_t next=tail.find_first_not_of(" \t\n\r",end);
    if (next==Text::npos) return Text::npos;
    return modifiers(tail,part(tail,next,tail[next]));
}
}
