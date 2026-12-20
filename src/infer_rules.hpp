#pragma once
#include "infer_lex.hpp"
#include <unordered_set>

namespace ct::infer {
using Names=std::unordered_set<View>;
enum class Style { ordinary, bare, prefix, bracket, postfix, ambiguous };
struct Function {
    Id name,arity,begin,end;
    View rule;
    Style style=Style::ordinary;
    Id optional=0;
    Id params=missing;
    bool receiver=false;
};

// These hints allow weaker forms (indentation or an end marker) but never
// select a language. Keep identifiers themselves case-sensitive.
inline String lower(View text) {
    String s(text);
    for (char& c:s) if (c>='A' && c<='Z') c+=32;
    return s;
}
inline bool marker(View s) {
    static const Names words{"fn","func","function","fun","def","defn","define","defun","let","proc",
        "procedure","sub","subroutine","method","routine","task","operation","macro","lambda","rec","template"};
    return words.contains(s) || (s.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")!=View::npos && words.contains(lower(s)));
}
inline bool control(View s) {
    static const Names words{"if","else","elseif","elif","then","while","for","foreach","loop","do",
        "switch","case","when","catch","try","finally","match","guard","with","unless","until","repeat",
        "new","delete","throw","raise","return","yield","await","sizeof","typeof","assert","select",
        "end","begin","is","in","and","or","not","as","class","interface","struct","enum","union",
        "object","record","module","namespace","package","import","from","using","include","type",
        "true","false","null","nil","self","this","super","call","print","echo","break","continue"};
    return words.contains(s) || (s.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")!=View::npos && words.contains(lower(s)));
}

class Rules {
protected:
    std::vector<Token> tokens;
    const Id size;
    size_t fuel;

    // An adversarial chain of overlapping candidate bodies must not turn
    // declaration detection or arity counting into an unbounded quadratic scan.
    void spend() {
        if (!fuel) throw Invalid{};
        --fuel;
    }
    View at(Id i) const { return i<size ? tokens[i].text : View{}; }
    bool word(Id i) const { return i<size && tokens[i].word; }
    bool head(Id i) const {
        return i<size && (!i || tokens[i-1].pos.line<tokens[i].pos.line);
    }
    // Treat a matching outer markup element as a document. Its examples
    // must not supply executable symbols or teach a declaration rule.
    bool markup() const {
        return size>=7 && at(0)=="<" && word(1) && at(size-4)=="<" &&
               at(size-3)=="/" && at(size-2)==at(1) && at(size-1)==">";
    }
    bool boundary(Id i) const {
        return head(i) || at(i-1)=="{" || at(i-1)=="}" || at(i-1)==";";
    }
    // A spread item at the start of a list or after a comma has no
    // receiver. A member access following a real expression still does.
    bool member_access(Id i) const {
        if (at(i-1)=="->") return !tokens[i-1].arm;
        if (at(i-1)=="::") return true;
        if (at(i-1)!=".") return false;
        return at(i-2)!="." || (at(i-3)!="[" && at(i-3)!=",") ||
               at(i-2).data()+1!=at(i-1).data();
    }
    bool qualified(Id i) const {
        auto s=at(i-1);
        bool attribute=s=="@" && (head(i-1) || tokens[i-1].pos.column+1==tokens[i].pos.column);
        return member_access(i) || attribute || (s==":" && !head(i) && word(i-2)) || s=="#";
    }
    Id next(Id i) const {
        if (i<size && tokens[i].mate!=missing && tokens[i].mate>i) return tokens[i].mate+1;
        return i+1;
    }
    // Count only top-level values, ignoring trailing separators and nested groups.
    Id comma_count(Id open,bool signature=false) {
        Id close=tokens[open].mate;
        Id count=0;
        bool value=false;
        for (Id i=open+1;i<close;i=next_item(i,signature)) {
            spend();
            if (at(i)=="," || at(i)==";") value=false;
            else if (!value) { ++count; value=true; }
        }
        return count;
    }

    // In a function with let bindings, resolve the outer name first in
    // "let f = f(...)" and hide it immediately after that callee. Never
    // extend this exception to recursive bindings or arbitrary expressions.
    bool same_initializer(Id name) const {
        return at(name-1)=="let" && at(name+1)=="=" && at(name+2)==at(name) &&
               !head(name+2) && at(name+3)=="(" && !head(name+3);
    }

    // Only a contiguous operator between an expression and a local
    // function can contribute an implicit argument. Exclude split operators.
    bool piped(Id i) const {
        if (i<3 || at(i-1)!=">" || at(i-2)!="|" || head(i) ||
            at(i-2).data()+1!=at(i-1).data()) return false;
        auto prev=at(i-3);
        return word(i-3) || prev.empty() || prev==")" || prev=="]" || prev=="}" || digit(prev.front());
    }

    // A bare function in a pipeline must consume the full stage. In a
    // parenthesized capture the placeholder already occupies its slot.
    Id pipe_arity(Id i,Id open,Id end) {
        if (open==missing) {
            if (i+1==end || head(i+1) || at(i+1)==";" || at(i+1)==")" ||
                at(i+1)=="," || (at(i+1)=="|" && at(i+2)==">")) return 1;
            return missing;
        }
        auto arity=comma_count(open);
        for (Id j=open+1;j<tokens[open].mate;j=next(j)) {
            spend();
            if (at(j)=="_") return arity;
        }
        return arity+1;
    }

    // Only a tight name<...> is type evidence. Keep angle brackets out of
    // the lexer stack so that ordinary comparisons never unbalance a file.
    Id after_angles(Id open) const {
        if (!open || at(open)!="<" || !word(open-1) ||
            at(open-1).data()+at(open-1).size()!=at(open).data()) return missing;
        Id depth=1;
        for (Id k=open+1;k<size && k-open<48;k=next(k)) {
            auto s=at(k);
            if (s=="<") ++depth;
            else if (s==">") {
                if (at(k-1)=="<" || at(k-1)==",") return missing;
                if (!--depth) return k+1;
            } else if (!word(k) && s!="," && s!="." && s!="::" && s!=":" && s!="?" &&
                       s!="*" && s!="&" && s!="[" && s!="(" && (s.empty() || !digit(s.front())))
                return missing;
        }
        return missing;
    }

    // A generic in an expression needs a following invocation. In a
    // signature it may also be a standalone parameter type.
    Id next_item(Id i,bool signature) const {
        if (at(i)=="<") {
            Id end=after_angles(i);
            if (end!=missing && (signature || at(end)=="(")) return end;
        }
        return next(i);
    }

    // Skip type parameters before looking for the value argument list.
    Id arguments(Id i) const {
        Id k=i+1;
        if (at(k)=="*" && (at(k+1)=="(" || at(k+1)=="[")) ++k;
        if (at(k)=="[") k=next(k);
        if (at(k)=="<") k=after_angles(k);
        return at(k)=="(" ? k : missing;
    }

    // A callable can be parenthesized before invocation. Only unwrap the
    // entire name in expression position. factory(callback)(x) calls the
    // returned value and is not evidence for an invocation of callback.
    Id invocation(Id i) const {
        auto open=arguments(i);
        if (open!=missing || at(i-1)!="(" || at(i+1)!=")") return open;
        Id left=i-1,right=i+1;
        while (at(right+1)!="(" && at(left-1)=="(" && at(right+1)==")") {
            if (i-left>=32) return missing;
            --left;
            ++right;
        }
        if (at(right+1)!="(" || head(right+1)) return missing;
        auto before=at(left-1);
        bool expression=before=="return" || before=="yield" || before=="await" ||
                        before=="=" || before==":=" || before=="=>" || before=="(" || before==",";
        if (!expression && !boundary(left)) return missing;
        return right+1;
    }

    // Stop at a dedent, sibling statement or enclosing block terminator.
    Id body_end(Id begin,Id indent,bool multiline) {
        Id i=begin;
        for (;i<size;i=next(i)) {
            spend();
            if (at(i)=="}" || at(i)==")" || at(i)=="]") break;
            if (!multiline && at(i)==";") break;
            if (i>begin && head(i) && (!multiline || tokens[i].pos.column<=indent)) break;
        }
        return i;
    }

    // A same-column body requires a real terminator. An absent end must not
    // claim every later line as the body of an unrelated function.
    Id explicit_end(Id begin,Id indent) {
        for (Id i=begin;i<size;i=next(i)) {
            spend();
            if (!word(i)) continue;
            auto s=lower(at(i));
            if (s=="end" || s=="endfunc" || s=="endfunction" || s=="endproc" || s=="endsub") return i;
            if (i>begin && head(i) && tokens[i].pos.column<=indent && marker(at(i))) break;
        }
        return missing;
    }

    // Recognize (define (name x) body), (defun name (x) body) and vector
    // parameter lists. Prefix calls are considered only inside such bodies.
    bool prefix(Id i,Function& fn) {
        if (at(i)!="(" || !word(i+1) || !marker(at(i+1))) return false;
        Id open=i+2;
        bool grouped=at(open)=="(";
        Id name=grouped ? open+1 : open;
        if (!grouped) ++open;
        // An explicitly named lambda has an extra enclosing pair.
        if (!grouped && at(open)=="(" && at(open+1)=="lambda" && at(open+2)=="(" &&
            tokens[open].mate+1==tokens[i].mate) open+=2;
        if (!word(name) || (!grouped && at(open)!="(" && at(open)!="[")) return false;
        Id body=next(open);
        // In f(fn(x) { ... }) the first parameter is not a function name.
        if (grouped && at(i+1)=="fn" && at(body)=="{") return false;
        if (body>=tokens[i].mate) return false;
        Id arity=0;
        for (Id k=open+1+Id(grouped);k<body-1;k=next(k)) {
            spend();
            if (at(k)!=",") ++arity;
        }
        fn={name,arity,body,tokens[i].mate,"prefix",Style::prefix};
        return true;
    }

    // A group of guarded equations needs an actual clause separator, not
    // just a vertically aligned list of alternatives.
    bool guarded(Id name,Id start,Function& fn) {
        if (at(start)!="|" || start<=name+1) return false;
        auto end=body_end(start,tokens[name].pos.column,true);
        for (Id j=start+1;j+1<end;j=next(j)) {
            spend();
            if (at(j)!="=") continue;
            fn={name,start-name-1,start,end,"guard",Style::bare};
            return true;
        }
        return false;
    }

    // A value binding becomes a function only if it ends in a named
    // parameter list and an arrow. Keep the inner recursive helper visible
    // in this body, without lifting that helper into the enclosing scope.
    bool returned_lambda(Id i,Function& fn) {
        if (at(i-1)!="let" || at(i+1)!="=" || at(i+2)!="let" || at(i+3)!="rec" ||
            at(i+4)!=at(i) || !head(i+2)) return false;
        auto end=body_end(i+2,tokens[i-1].pos.column,true);
        for (Id j=i+5;j+3<end;j=next(j)) {
            spend();
            if (at(j)!="in" || at(j+1)!="fun" || !word(j+2)) continue;
            Id k=j+2;
            while (k<end && k-j<18 && word(k)) ++k;
            if (at(k)!="->" || k+1>=end) continue;
            fn={i,k-j-2,i+2,end,"closure",Style::bare};
            return true;
        }
        return false;
    }

    // Most bare equations have identifier arguments. A pattern function
    // has an extra implicit argument supplied to its case clauses.
    bool equation(Id i,bool hint,Function& fn) {
        if (!hint && !head(i)) return false;
        static const Names qualifiers{"const","var","val","static","local","global","final","export","public",
            "private","int","string","float","double","char","bool","long","auto","readonly","unsigned"};
        if (qualifiers.contains(at(i))) return false;
        Id k=i+1;
        Id arity=0;
        while (k<size && k-i<=16 && !head(k)) {
            if (hint && at(k)=="~" && word(k+1)) ++k;
            if (!word(k)) break;
            ++arity;
            ++k;
        }
        // A trailing unit argument can defer evaluation. Record the
        // binding, without asserting that a partial application calls it.
        if (hint && arity && at(k)=="(" && at(k+1)==")" && at(k+2)=="=") {
            k+=2;
            ++arity;
        }
        if (at(k)=="|") return guarded(i,k,fn);
        if (at(k)!="=" || k+1>=size || head(k)) return false;
        bool implicit=hint && at(k+1)=="function" && at(k+2)!="(" && k+2<size;
        if (!implicit && k==i+1) return false;
        if (control(at(i+1)) || marker(at(i+1))) return false;
        // A function-valued assignment belongs to its own name, not to the
        // preceding qualifier or to a destructuring pattern.
        bool letBlock=head(k+1) && at(k+1)=="let";
        if (!hint && (at(k+1)=="(" || (marker(at(k+1)) && !letBlock))) return false;
        Id indent=tokens[i].pos.column;
        for (Id j=i;j>0 && i-j<16 && !boundary(j);--j) indent=tokens[j-1].pos.column;
        auto begin=k+1+Id(implicit);
        bool multi=head(begin);
        if (multi && tokens[begin].pos.column<=indent) return false;
        auto end=body_end(begin,indent,multi || (hint && at(begin)=="match"));
        if (begin>=end) return false;
        if (!hint && letBlock) {
            bool hasIn=false;
            for (Id j=begin+1;j+1<end;j=next(j)) {
                spend();
                if (at(j)=="in") { hasIn=true; break; }
            }
            if (!hasIn) return false;
        }
        fn={i,arity+Id(implicit),begin,end,hint?"bare":"equation",Style::bare};
        return true;
    }

    // A second argument group or multiplication can follow an ordinary
    // call. Require a named declaration (possibly with a receiver) first.
    bool named_header(Id result) const {
        if (head(result) || at(result-1)!=")") return false;
        auto open=tokens[result-1].mate;
        if (open<2 || !word(open-1) || head(open-1)) return false;
        Id intro=open-2;
        if (at(intro)==")") {
            auto receiver=tokens[intro].mate;
            if (!receiver) return false;
            intro=receiver-1;
        }
        auto s=at(intro);
        return s=="func" || s=="fn" || s=="fun" || s=="function" || s=="proc";
    }

    // Accept simple result names, qualified names and tight pointers.
    // In a tuple require two complete types, never an expression or callback.
    Id result_before_brace(Id start) const {
        if (!named_header(start)) return start;
        bool tuple=at(start)=="(";
        Id i=start+Id(tuple);
        Id end=tuple ? tokens[start].mate : size;
        Id count=0;
        while (i<end && i-start<=32) {
            if (at(i)=="*" && word(i+1) && at(i).data()+1==at(i+1).data()) ++i;
            if (!word(i)) return start;
            ++i;
            if (at(i)=="." && word(i+1)) i+=2;
            ++count;
            if (!tuple) return at(i)=="{" ? i : start;
            if (i==end) break;
            if (at(i)!="," || i+1==end) return start;
            ++i;
        }
        if (i!=end || count<2 || at(end+1)!="{") return start;
        return end+1;
    }

    // Keep a type suffix only when a body follows it. An arrow followed
    // by an expression is left for the expression-body recognizer.
    Id after_type(Id k) const {
        if (at(k)=="*" || at(k)=="(") return result_before_brace(k);
        if (at(k)!=":" && at(k)!="->" && !word(k) && at(k)!="!" && at(k)!="?" && at(k)!="[") return k;
        Id a=k;
        if (at(k)==":" || at(k)=="->") ++a;
        for (Id j=a;j<size && j-k<=32;j=next(j)) {
            auto s=at(j);
            // Type applications and tuple results must end at a real body.
            if (at(k)=="->" && s=="(" && (word(j-1) || at(j-1)=="#")) {
                if (at(next(j))=="{") return next(j);
                if (at(j-1)=="fn" && at(next(j))=="->") {
                    j=next(j);
                    continue;
                }
            }
            if (at(k)=="->" && s=="#" && at(j+1)=="(") continue;
            if (at(k)=="return" && s=="is" && at(j+1)=="(" && at(next(j+1))==";") return j;
            if (s=="returns" && at(j+1)=="(" && at(next(j+1))=="{") return next(j+1);
            // A brace-delimited error set followed by a union separator
            // belongs to the result type. Its members are not statements.
            if (s=="{" && at(j-1)=="error" && at(next(j))=="!") continue;
            if (s=="{" && at(j+1)=="." && at(next(j))=="=") return next(j);
            if (s=="{" || s=="=" || s=="=>" || s==":") return j;
            if (head(j) && at(k)==":" && j>a && at(a)!="return") return j;
            if (head(j) || s==";" || s=="}" || s=="(" || s==")") break;
            if (!word(j) && s!="*" && s!="?" && s!="!" && s!="[" && s!="<" && s!=">" &&
                s!="." && s!="::" && s!="&" && s!=",") break;
        }
        return k;
    }

    // A Horn clause needs a complete goal list ending at a physical
    // period. Ignore ground facts and keep duplicate heads ambiguous.
    bool clause(Id i,Function& fn) {
        if (!head(i) || !word(i) || at(i).front()<'a' || at(i).front()>'z' || at(i+1)!="(") return false;
        Id sep=next(i+1);
        if (at(sep)!=":-") return false;
        Id start=sep+1;
        for (Id end=start;end<size;end=next(end)) {
            spend();
            if (at(end)==":-" || at(end)==";") break;
            if (at(end)!="." || (end+1<size && !head(end+1))) continue;
            if (end==start) return false;
            fn={i,comma_count(i+1),start,end,"clause"};
            return true;
        }
        return false;
    }

    // A keyword in one language can be an ordinary name in another.
    // Require an explicit function marker and a typed braced definition.
    bool explicit_name(Id i) const {
        if (at(i-1)!="fn" || head(i) || at(i+1)!="(") return false;
        Id arrow=next(i+1);
        return at(arrow)=="->" && at(after_type(arrow))=="{";
    }

    // A signature alone is not evidence of a definition. Require a following
    // body and reject control expressions, prototypes and qualified receivers.
    bool declaration(Id i,Function& fn) {
        if (!word(i) || marker(at(i))) return false;
        if (control(at(i)) && !explicit_name(i)) return false;
        bool hint=!head(i) && word(i-1) && marker(at(i-1));

        // A Go or V receiver is a separate parenthesized binding. Keep
        // its name out of the ordinary parameter list and arity count.
        if (i && at(i-1)==")" && at(i+1)=="(") {
            Id left=tokens[i-1].mate;
            if (left<i && left>0 && (at(left-1)=="fn" || at(left-1)=="func")) {
                Id name=left+1;
                if (at(name)=="mut") ++name;
                Id type=name+1;
                if (at(type)=="*" || at(type)=="&") ++type;
                if (word(name) && word(type) && type+2==i) {
                    if (!with_parameters(i,i+1,true,false,false,fn)) return false;
                    fn.receiver=true;
                    return true;
                }
            }
        }
        bool typed=!head(i) && word(i-1) && !control(at(i-1));
        // An explicit self receiver after a declaration keyword is stronger
        // evidence than an ordinary qualified expression or field access.
        if (at(i-1)=="." && (at(i-2)=="self" || at(i-2)=="this") && marker(at(i-3))) hint=true;
        if ((!hint && qualified(i)) || (!boundary(i) && !hint && !typed && at(i-1)!="*" && at(i-1)!=">")) return false;
        Id open=arguments(i);
        bool assigned=at(i+1)=="=" || at(i+1)==":=" || at(i+1)=="<-" ||
                      (at(i+1)=="::" && marker(at(i+2)));
        if (assigned) {
            if (hint && returned_lambda(i,fn)) return true;
            if (hint && at(i+1)=="=" && at(i+2)=="function" && at(i+3)!="(") return equation(i,hint,fn);
            if (hint && at(i-1)=="template" && head(i+2) && tokens[i+2].pos.column>tokens[i-1].pos.column) {
                fn={i,0,i+2,body_end(i+2,tokens[i-1].pos.column,true),"indented"};
                return true;
            }
            open=i+2;
            if (word(open) && at(open+1)=="=>" && open+2<size) {
                auto begin=open+2;
                auto end=body_end(begin,tokens[i].pos.column,head(begin));
                if (begin==end) return false;
                fn={i,1,begin,end,"lambda"};
                return true;
            }
            if (word(open) && marker(at(open))) { ++open; hint=true; }
            if (at(open)!="(") return false;
        }
        if (open==missing) {
            if (hint && at(i+1)=="{") {
                auto second=next(i+1);
                if (at(second)=="{") {
                    // Two consecutive groups distinguish a parameter list
                    // from the body. Nested groups count as one parameter.
                    Id arity=0;
                    for (Id k=i+2;k<second-1;k=next(k)) { spend(); ++arity; }
                    fn={i,arity,second+1,tokens[second].mate,"bracket",Style::bracket};
                    return true;
                }
                fn={i,0,i+2,tokens[i+1].mate,"brace"};
                return true;
            }
            if (hint && at(i-1)!="let" && head(i+1) &&
                tokens[i+1].pos.column>tokens[i-1].pos.column) {
                auto end=body_end(i+1,tokens[i-1].pos.column,true);
                fn={i,0,i+1,end,"indent"};
                return true;
            }
            return equation(i,hint,fn);
        }
        return with_parameters(i,open,hint,typed,assigned,fn);
    }

    // Match the strongest body boundary available after a parameter list.
    bool with_parameters(Id i,Id open,bool hint,bool typed,bool assigned,Function& fn) {
        Id k=next(open);
        if (k>=size || tokens[k].arm) return false;
        // An attribute-like type constructor must be followed immediately
        // by a block. Limit this form to marker-led declarations.
        if (hint && at(k)=="@" && word(k+1) && at(k+2)=="(" && at(next(k+2))=="{")
            k=next(k+2);
        // V and Go can return a tuple immediately before a braced body.
        if (hint && at(k)=="(" && at(next(k))=="{" && at(i-1)==")")
            k=next(k);
        // A trailing lambda block is an argument to a call, not its body.
        if ((at(k)=="{" || at(k)=="do") && at(k+1)=="|") return false;
        if (at(k)==":" && at(k+1)=="<" && at(k+2)=="/") return false;
        if (at(k)=="{" && at(k+1)=="." && at(next(k))=="=") k=next(k);
        auto indent=tokens[i].pos.column;
        for (Id j=i;j>0 && i-j<16 && !boundary(j);--j) indent=tokens[j-1].pos.column;
        Id start=after_type(k);
        View rule;
        Id begin=0,end=0;
        auto s=at(start);
        if (s=="{") {
            rule="brace";
            begin=start+1;
            end=tokens[start].mate;
        } else if (hint && s=="is" && at(start+1)=="(" && at(next(start+1))==";") {
            rule="expression";
            begin=start+2;
            end=tokens[start+1].mate;
            if (begin>=end) return false;
        } else if (s=="=" || s=="=>" || s=="->" || s==":=") {
            if (!hint && !boundary(i) && !assigned && !typed) return false;
            begin=start+1;
            if (begin>=size) return false;
            bool multi=head(begin);
            if (multi && tokens[begin].pos.column<=indent) return false;
            end=body_end(begin,indent,multi);
            if (begin==end) return false;
            rule=multi?"indented":"expression";
        } else {
            bool colon=s==":";
            bool explicit_block=word(start) && (lower(s)=="do" || lower(s)=="begin" || lower(s)=="is");
            if (colon || explicit_block) ++start;
            if (start>=size) return false;
            bool shaped=typed && head(i-1);
            if (!hint && !explicit_block && !shaped) return false;
            if (head(start) && tokens[start].pos.column>indent) {
                begin=start;
                end=body_end(begin,indent,true);
                rule=hint || colon || explicit_block?"indent":"repeated";
            } else if (colon && hint && !head(start) && !head(start+1) && at(start)!=";") {
                begin=start;
                end=body_end(begin,indent,false);
                rule="inline";
            } else if ((explicit_block || (hint && (head(start) || lower(s)=="return"))) &&
                       (end=explicit_end(start,indent))!=missing) {
                begin=start;
                rule="end";
            } else return false;
        }
        if (begin>end) return false;
        auto arity=comma_count(open,true);
        // A standalone star separates positional and keyword parameters.
        for (Id j=open+1;j<tokens[open].mate;j=next_item(j,true)) {
            spend();
            if (at(j)=="*" && (j==open+1 || at(j-1)==",") && at(j+1)==",") { --arity; break; }
        }
        if (at(open+1)=="void" && tokens[open].mate==open+2) arity=0;
        fn={i,arity,begin,end,rule,Style::ordinary};
        fn.params=open;
        fn.optional=optional_count(open,arity);
        return true;
    }

    // Only trailing parameters with their own defaults can be omitted.
    Id optional_count(Id open,Id arity) {
        Id optional=0;
        bool defaulted=false;
        for (Id j=open+1;j<tokens[open].mate;j=next_item(j,true)) {
            spend();
            if (at(j)=="=") defaulted=true;
            if (at(j)=="," || at(j)==";") {
                optional=defaulted?optional+1:0;
                defaulted=false;
            }
        }
        if (defaulted) ++optional;
        else if (at(tokens[open].mate-1)!=",") optional=0;
        return optional<=arity && optional<=16 ? optional : 0;
    }

    explicit Rules(View text):tokens(Lexer(text).run()),size(Id(tokens.size())),fuel(size_t(size)*32+512) {}
};
}
