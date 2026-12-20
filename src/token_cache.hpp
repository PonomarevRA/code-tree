#pragma once
#include "extra_lexer.hpp"
#include <algorithm>
#include <stdexcept>

namespace ct::extra {
// Half-open ranges include both braces. Callers validate the surrounding
// bytes using the live syntax tree or the native stream's span fingerprints.
struct TokenEdit {
    Id first=0,oldEnd=0,newEnd=0;
};

struct TokenStats {
    size_t tokensLexed=0,tokensReused=0,lexBytes=0;
};

// Only offsets survive a source replacement. The lexical and typed scanners
// borrow token text from the current file, never from the previous buffer.
class TokenCache {
    static constexpr Id literalBit=1u<<31;
    static constexpr Id linkBit=1u<<30;
    struct Row {
        // Only one-byte delimiters have mates. A shared slot keeps each
        // entry at 16 bytes without losing literal lengths or coordinates.
        Id offset,span,line,column;
        Id mate() const { return span&linkBit ? span&~linkBit : UINT32_MAX; }

        // Rebase a preserved token against the current source and delimiter table.
        template<class T> T restore(View source,Id byteDelta=0,Id after=UINT32_MAX,Id countDelta=0) const {
            Id link=mate();
            if (link==UINT32_MAX) {
                T token{source.substr(offset+byteDelta,span&~literalBit),line,column};
                if constexpr (requires {token.literal;}) token.literal=bool(span&literalBit);
                return token;
            }
            if (link>=after) link+=countDelta;
            return {source.substr(offset+byteDelta,1),line,column,link};
        }
    };
    std::vector<Row> rows;
    TokenEdit edit;
    TokenStats* stats=nullptr;
    Language previous=Language::unsupported;
    bool fresh=false;

    // Limit compact token storage independently of the method facts budget.
    // Every lexer token, including a template boundary, points into source.
    template<class Tokens> void remember(View source,Language lang,const Tokens& tokens) {
        rows.clear();
        previous=lang;
        const auto bytes=std::min<size_t>(2u<<20,std::max<size_t>(8192,source.size()*8));
        if (tokens.size()>bytes/sizeof(Row)) return;
        rows.reserve(tokens.size());
        for (const auto& t:tokens) {
            Id span=Id(t.text.size());
            if constexpr (requires {t.literal;}) {
                if (t.literal) span|=literalBit;
            }
            if (t.mate!=none) span=linkBit|Id(t.mate);
            rows.push_back({Id(t.text.data()-source.data()),span,t.line,t.column});
        }
        fresh=true;
    }

    // A Tree-sitter brace must also be an actual matched delimiter in our
    // lexer. For example, a brace swallowed by an opaque literal is unsafe.
    template<class Tokens,class Lex>
    bool patch(View source,Language lang,Tokens& result,Lex lex) {
        using T=typename Tokens::value_type;
        if (!edit.oldEnd || previous!=lang) return false;
        auto first=std::lower_bound(rows.begin(),rows.end(),edit.first,
                                   [](const Row& row,Id at){return row.offset<at;});
        if (first==rows.end() || first->offset!=edit.first || first->mate()>=rows.size()) return false;
        const auto begin=Id(first-rows.begin()),end=first->mate();
        if (end<=begin || rows[end].offset!=edit.oldEnd-1)
            return false;
        auto body=source.substr(edit.first,edit.newEnd-edit.first);
        // Nested template substitutions have a lexer depth budget that a
        // standalone slice cannot infer from its opening brace.
        if ((lang==Language::js || lang==Language::ts) &&
            body.find('`')!=none && source.find('`')<edit.first) return false;
        auto middle=lex(body,first->line,first->column);
        // A new line comment could hide the last brace after an earlier close.
        if (middle.size()<2 || middle.front().mate!=middle.size()-1 ||
            middle.back().text.data()!=source.data()+edit.newEnd-1) return false;
        auto count=rows.size()-(end-begin+1)+middle.size();
        if (count>2*1024*1024) throw Invalid{};

        // Offsets and mate IDs are unsigned. The modular delta also covers
        // shrinking edits because no surviving position can become negative.
        Id byteDelta=edit.newEnd-edit.oldEnd;
        Id countDelta=Id(count)-Id(rows.size());
        result.reserve(count);
        for (Id i=0;i<begin;++i)
            result.push_back(rows[i].restore<T>(source,0,end+1,countDelta));
        for (auto t:middle) {
            if (t.mate!=none) t.mate+=begin;
            result.push_back(t);
        }
        // Only the remainder of the closing line has a column offset.
        for (Id i=end+1;i<rows.size();++i) {
            auto t=rows[i].restore<T>(source,byteDelta,end+1,countDelta);
            if (t.line==rows[end].line) t.column+=middle.back().column-rows[end].column;
            t.line+=middle.back().line-rows[end].line;
            result.push_back(t);
        }
        stats->tokensLexed+=middle.size();
        stats->tokensReused+=count-middle.size();
        stats->lexBytes+=body.size();
        return true;
    }

public:
    // Find the innermost old pair strictly enclosing the differing bytes.
    // Only consult bytes in the unchanged prefix and suffix of the new input.
    TokenEdit enclosing(View source,Id prefix,Id oldEnd,Id newEnd) const {
        if (!fresh) return {};
        auto cursor=std::lower_bound(rows.begin(),rows.end(),prefix,
                                    [](const Row& row,Id at){return row.offset<at;});
        while (cursor!=rows.begin()) {
            const auto& row=*--cursor;
            auto close=row.mate();
            if (close>=rows.size() || rows[close].offset<oldEnd || source[row.offset]!='{') continue;
            Id last=newEnd+(rows[close].offset-oldEnd);
            if (last>=source.size() || source[last]!='}') return {};
            if (row.offset && previous==Language::csharp &&
                (source[row.offset-1]=='@' || source[row.offset-1]=='$')) return {};
            return {row.offset,rows[close].offset+1,last+1};
        }
        return {};
    }

    // Start one revision. An unchanged typed second pass can use the freshly
    // packed table without counting the same tokens a second time.
    void begin(TokenEdit range,TokenStats& counters) {
        fresh=false;
        edit=range;
        stats=&counters;
    }

    // Lex a proven body in isolation. If the scanners disagree about scope,
    // the ordinary whole-file lexer remains the authority for native facts.
    template<class Lex> auto read(View source,Language lang,Lex lex) {
        if (!stats) return lex(source,1,1);
        using Tokens=decltype(lex(source,1,1));
        using T=typename Tokens::value_type;
        Tokens result;
        if (fresh && previous==lang) {
            result.reserve(rows.size());
            for (const auto& row:rows) result.push_back(row.restore<T>(source));
            return result;
        }
        bool reused=false;
        try { reused=patch(source,lang,result,lex); }
        catch (const Invalid&) { reused=false; }
        catch (const std::invalid_argument&) { reused=false; }
        if (!reused) {
            // Never reuse a prior generation if this full pass fails.
            rows.clear();
            result=lex(source,1,1);
            stats->tokensLexed+=result.size();
            stats->lexBytes+=source.size();
        }
        remember(source,lang,result);
        return result;
    }

    // The shared native lexer consumes the same slice contract as the C# lexer.
    std::vector<Token> read(View source,Language lang) {
        return read(source,lang,[lang](View input,Id line,Id col){
            return Lexer(input,lang,line,col).run();
        });
    }
};
}
