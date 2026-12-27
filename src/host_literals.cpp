#include "host_literals.hpp"
#include <algorithm>
#include <charconv>

namespace ct::queries {
bool javascript_flags(std::string_view suffix) {
    if (suffix.size()>8 || suffix.find_first_not_of("dgimsuvy")!=std::string_view::npos) return false;
    for (size_t j=0;j<suffix.size();++j) if (suffix.find(suffix[j])!=j) return false;
    return suffix.find('v')==std::string_view::npos || suffix.find('u')==std::string_view::npos;
}

namespace {
using View=std::string_view;
bool name(unsigned char c) {
    return c=='_' || c>=128 || (c>='0' && c<='9') || (c>='a' && c<='z') || (c>='A' && c<='Z');
}

// Recognize expression-start contexts without treating division as a regex.
bool regex_start(View left) {
    auto last=left.find_last_not_of(" \t\r\n");
    if (last==View::npos) return true;
    // Postfix increment and decrement leave a value on the left of division.
    if (last && (left[last]=='+' || left[last]=='-') && left[last-1]==left[last]) return false;
    // Exclude '<' to leave JSX closing tags intact for subsequent tokens.
    if (View("([{!~?,;:=&|%^+*->").find(left[last])!=View::npos) return true;
    size_t begin=last+1;
    while (begin && name(left[begin-1])) --begin;
    if (begin && left[begin-1]=='$') return false;
    auto previous=left.find_last_not_of(" \r\n\t",begin?begin-1:0);
    if (begin && previous!=View::npos && left[previous]=='.') return false;
    auto token=left.substr(begin,last+1-begin);
    return token=="return" || token=="case" || token=="throw" || token=="yield" ||
           token=="await" || token=="typeof" || token=="void";
}

class Scanner {
    static constexpr size_t limit=16*1024;
    View text;
    const std::function<void(const Literal&)>& emit;
    bool py,cs,js,java,cpp,go,rust;
    Literal item{};
    size_t i=0,previous=0;

    // Zero at EOF is never a delimiter.
    char at(size_t p) const { return p<text.size()?text[p]:0; }

    // Consume a block comment, allowing nested delimiters in Rust.
    void comment() {
        i+=2;
        size_t level=1;
        while (i<text.size() && level) {
            if (text[i]=='*' && at(i+1)=='/') { --level; i+=2; }
            else if (rust && text[i]=='/' && at(i+1)=='*') { ++level; i+=2; }
            else ++i;
        }
    }

    // A slash inside a character class or an escaped slash belongs to
    // the pattern. The suffix is validated separately from its raw body.
    void javascript() {
        auto start=i++;
        bool group=false;
        while (i<text.size()) {
            char c=text[i++];
            if (c=='\n' || c=='\r') break;
            if (c=='\\' && i<text.size()) {
                if (at(i)=='\n' || at(i)=='\r') break;
                ++i;
            } else if (c=='[') group=true;
            else if (c==']') group=false;
            else if (c=='/' && !group) {
                auto end=i-1;
                auto flags=i;
                while (name(at(i))) ++i;
                auto suffix=text.substr(flags,i-flags);
                if (end-start-1>limit || !javascript_flags(suffix)) return;
                item.flags=suffix;
                item.regex=true;
                publish_raw(start,start+1,end);
                item.regex=false;
                item.flags.clear();
                return;
            }
        }
    }

    // Consume one token. Comments preserve the JS expression context.
    // Only unquoted braces affect the nesting count in a template.
    void advance(unsigned depth,size_t& braces) {
        auto tail=text.substr(i);
        if (py?tail.front()=='#':tail.starts_with("//")) {
            i=std::min(text.find_first_of("\r\n",i),text.size());
            return;
        }
        if (!py && tail.starts_with("/*")) { comment(); return; }
        auto c=tail.front();
        if (js && c=='/' && regex_start(text.substr(0,previous))) javascript();
        else if (!quoted(depth)) {
            if (depth && c=='{') ++braces;
            if (depth && c=='}') --braces;
            ++i;
        }
        if (View(" \r\n\t").find(c)==View::npos) previous=i;
    }

    // Continue scanning past oversized literals without retaining more bytes.
    void put(char byte,size_t origin) {
        if (item.value.size()>limit) return;
        item.value+=byte;
        item.offsets.push_back(origin);
    }

    // Map a decoded Unicode scalar to the backslash of the original escape.
    bool unicode(char tag,size_t start) {
        size_t count=tag=='x'?2:(tag=='u'?4:8);
        if (text.size()-i<count) return false;
        unsigned n=0;
        auto end=text.data()+i+count;
        auto result=std::from_chars(text.data()+i,end,n,16);
        if (result.ec!=std::errc{} || result.ptr!=end || n>0x10ffff || (n>=0xd800 && n<=0xdfff))
            return false;
        i+=count;
        scalar(n,start);
        return true;
    }

    // Emit a validated code point and retain the host offset for every byte.
    void scalar(unsigned n,size_t start) {
        if (n<128) { put(char(n),start); return; }
        int shift=n<0x800?6:(n<0x10000?12:18);
        unsigned lead=shift==6?0xc0:(shift==12?0xe0:0xf0);
        put(char(lead|(n>>shift)),start);
        while (shift) { shift-=6; put(char(0x80|((n>>shift)&63)),start); }
    }

    // Ordinary backslash escapes differ from Python's raw quoting, where
    // an escaped delimiter remains part of the string including its slash.
    bool escape(bool raw) {
        auto start=i++;
        if (i==text.size()) return false;
        char c=text[i++];
        if (raw) { put('\\',start); put(c,start+1); return true; }
        if (c=='\r' || c=='\n') {
            if (c=='\r' && at(i)=='\n') ++i;
            return true;
        }
        if (c=='u' || c=='x' || c=='U') return unicode(c,start);
        if ((py || java || cpp || go) && c>='0' && c<='7') {
            // Ordinary host octals have already been decoded by the time a
            // regex compiler sees the string, so they cannot be backreferences.
            unsigned n=c-'0';
            size_t extra=java && c>'3'?1:2;
            while (extra && at(i)>='0' && at(i)<='7') {
                n=n*8+text[i++]-'0';
                --extra;
            }
            if (n>127 && (cpp || go)) return false;
            scalar(n,start);
            return true;
        }
        auto code=View("abfnrtv0").find(c);
        if (code!=View::npos) c="\a\b\f\n\r\t\v\0"[code];
        else if (py && c!='\\' && c!='"' && c!='\'') put('\\',start);
        put(c,start);
        return true;
    }

    // A template's interpolated value is dynamic. Its JS expressions
    // may still contain complete slash literals which are safe to report.
    void expression(unsigned depth) {
        if (depth>24) { i=text.size(); return; }
        size_t braces=1;
        if (js) previous=i;
        while (i<text.size() && braces) advance(depth,braces);
    }

    // A raw C++ delimiter has at most sixteen characters. Consume the
    // complete token even when no output can be emitted for its size.
    bool raw_cpp(size_t p,unsigned depth) {
        auto tail=text.substr(p+2,17);
        auto n=tail.find('(');
        if (n==View::npos || tail.substr(0,n).find_first_of(" \t\r\n\\)")!=View::npos) return false;
        auto close=")"+std::string(tail.substr(0,n))+"\"";
        auto begin=p+3+n;
        auto end=text.find(close,begin);
        if (end==View::npos) { i=text.size(); return true; }
        size_t start=i;
        i=end+close.size();
        if (!depth) publish_raw(start,begin,end);
        return true;
    }

    // Copy an undecoded span while retaining byte origins, including any
    // backslashes. Go strips CR bytes from raw literals.
    void publish_raw(size_t start,size_t begin,size_t end) {
        if (end-begin>limit) return;
        item.value.clear();
        item.offsets.clear();
        for (auto j=begin;j<end;++j) if (!go || text[j]!='\r') put(text[j],j);
        publish(start,end);
    }

    // Rust raw strings close with the same number of hashes as the opener.
    bool raw_rust(unsigned depth) {
        size_t p=i+1;
        while (at(p)=='#' && p-i<=255) ++p;
        if (at(p)!='"') return false;
        auto close="\""+std::string(p-i-1,'#');
        auto end=text.find(close,p+1);
        if (end==View::npos) { i=text.size(); return true; }
        auto start=i;
        i=end+close.size();
        if (!depth) publish_raw(start,p+1,end);
        return true;
    }

    // Include delimiters in the host range but keep the pattern unwrapped.
    void publish(size_t start,size_t closing) {
        item.start=start;
        item.previous=previous;
        item.end=i;
        item.offsets.push_back(closing);
        emit(item);
    }

    struct Quoting {
        bool raw=false,verbatim=false,dynamic=false,bytes=false;
    };

    // Recognize prefixes before the quote so API callers can inspect the
    // source immediately before a verbatim, interpolated or raw literal.
    bool quoted(unsigned depth) {
        size_t p=i;
        Quoting mode;
        if (go && at(i)=='`') {
            auto end=text.find('`',i+1);
            if (end==View::npos) { i=text.size(); return true; }
            i=end+1;
            if (!depth) publish_raw(p,p+1,end);
            return true;
        }
        if (rust) {
            if (at(i)=='r' && (!i || !name(at(i-1))) && raw_rust(depth)) return true;
            // A lifetime starts like a character literal without its closer.
            if (at(i)=='\'' && name(at(i+1)) && at(i+2)!='\'') return false;
        }
        if (js && at(i)=='S' && (!i || !name(at(i-1))) &&
            text.substr(i,10)=="String.raw" && at(i+10)=='`') {
            p+=10;
            mode.raw=true;
        }
        if (cs) {
            if (at(p)=='@') { mode.verbatim=true; ++p; }
            if (at(p)=='$') {
                mode.dynamic=true;
                while (at(p)=='$') ++p;
                if (at(p)=='@') { mode.verbatim=true; ++p; }
                if (at(p)!='"') { i=p; return true; }
            }
        } else if ((py || cpp) && (!p || !name(at(p-1)))) {
            if (cpp) {
                if (text.substr(p,2)=="u8") p+=2;
                else if (at(p)=='L' || at(p)=='u' || at(p)=='U') ++p;
                if (at(p)=='R' && at(p+1)=='"') return raw_cpp(p,depth);
            } else {
                while (p-i<2 && at(p) && View("fFrRbBuU").find(at(p))!=View::npos) {
                    char c=at(p++);
                    mode.raw|=c=='r' || c=='R';
                    mode.dynamic|=c=='f' || c=='F';
                    mode.bytes|=c=='b' || c=='B';
                }
            }
        }
        return body(p,mode,depth);
    }

    // Consume a literal at quote offset p using the host quoting mode. Return
    // false for non-literals. Only publish static values at the outer depth.
    bool body(size_t p,Quoting mode,unsigned depth) {
        auto [raw,verbatim,dynamic,bytes]=mode;
        char quote=at(p);
        bool tick=js && quote=='`';
        if (quote!='"' && quote!='\'' && !tick) return false;
        if (cpp && quote=='\'' && p==i && p && name(at(p-1)) && name(at(p+1))) return false;
        size_t width=1;
        if ((py || java || cs) && !verbatim && at(p+1)==quote && at(p+2)==quote) {
            width=3;
            if (cs) while (at(p+width)==quote) ++width;
        }
        bool keep=!depth && !dynamic && !bytes && (py || js || quote=='"');
        auto start=i;
        i=p+width;
        if (!depth) { item.value.clear(); item.offsets.clear(); }
        while (i<text.size()) {
            char c=text[i];
            if (c==quote) {
                if (verbatim && at(i+1)=='"') {
                    if (keep) put(c,i);
                    i+=2;
                    continue;
                }
                auto first=i;
                while (i<first+width && at(i)==quote) ++i;
                if (i-first==width) {
                    if (keep && item.value.size()<=limit) publish(start,first);
                    return true;
                }
                if (keep) for (auto j=first;j<i;++j) put(quote,j);
            } else if ((tick && c=='$' && at(i+1)=='{') || (dynamic && width==1 && c=='{')) {
                keep=false;
                if (!tick && at(i+1)=='{') { i+=2; continue; }
                i+=tick?2:1;
                expression(depth+1);
            } else if (c=='\\' && !verbatim && !(cs && width>=3)) {
                if (keep) keep=escape(raw);
                // Python f-strings still recognize fields and doubled braces after a backslash.
                else if (py && dynamic && at(i+1)=='{') ++i;
                else i+=std::min<size_t>(2,text.size()-i);
            } else if ((c=='\n' || c=='\r') && width==1 && !tick && !verbatim) return true;
            else {
                if (keep) put(c,i);
                ++i;
            }
        }
        return true;
    }
public:
    Scanner(View source,View provider,const std::function<void(const Literal&)>& output):
        text(source),emit(output),py(provider=="native-python"),cs(provider=="native-csharp"),
        js(provider=="native-javascript" || provider=="native-typescript"),java(provider=="native-java"),
        cpp(provider=="native-cpp" || provider=="native-c"),go(provider=="native-go"),
        rust(provider=="native-rust") {}
    // Forward static literals in source order, keeping no per-file table.
    void run() {
        if (!py && !cs && !js && !java && !cpp && !go && !rust) return;
        size_t braces=0;
        while (i<text.size()) advance(0,braces);
    }
};
}

void literals(View text,View provider,const std::function<void(const Literal&)>& emit) {
    Scanner(text,provider,emit).run();
}
}
