#pragma once
#include <string_view>
#include <vector>

namespace ct::business {
// Track literal psql conditions only. No variable lookup or shell evaluation.
// An unknown condition makes every remaining alternative uncertain.
class Psql {
    using Text=std::string_view;
    struct Branch { bool active,available,unknown; };
    std::vector<Branch> branches;
    bool literal=false;
    bool opaque=false;
    bool enabled=false;
    bool terminates=false;

    // psql accepts case-insensitive boolean words and numeric 0/1.
    static bool same(Text value,Text word) {
        if (value.size()!=word.size()) return false;
        for (size_t i=0;i<word.size();++i) {
            char c=value[i];
            if (c>='A' && c<='Z') c+=32;
            if (c!=word[i]) return false;
        }
        return true;
    }

    // Keep quoted arguments opaque, including any apparent control command.
    // Shell and file-pipe commands consume the rest of the physical line.
    static size_t boundary(Text s,size_t i,Text command) {
        bool line=command=="!" || command=="w" || command=="copy";
        char quote=0;
        for (;i<s.size() && s[i]!='\n' && s[i]!='\r';++i) {
            if (line) continue;
            char c=s[i];
            if (quote) {
                if (c==quote) quote=0;
                else if (c=='\\' && i+1<s.size() && s[i+1]!='\n' && s[i+1]!='\r') ++i;
            } else if (c=='\\') break;
            else if (c=='\'' || c=='"' || c=='`') quote=c;
        }
        return i;
    }
public:
    // In plain SQL mode only standalone inspection and connection commands
    // have a known boundary independent of the current query buffer.
    size_t standalone(Text s) const {
        if (literal || opaque || (!s.starts_with("\\d") && !s.starts_with("\\c"))) return 0;
        size_t end=s.find_first_of(" \t\r\n\\",1);
        if (end==Text::npos) end=s.size();
        auto cmd=s.substr(1,end-1);
        if (cmd!="d" && cmd!="d+" && cmd!="c" && cmd!="connect") return 0;
        size_t stop=boundary(s,end,cmd);
        // Recover the query immediately following the client command.
        // Intervening commands and DDL need their own parser context.
        size_t next=s.find_first_not_of(" \t\r\n",stop);
        if (next==Text::npos) return 0;
        Text query=s.substr(next);
        query=query.substr(0,query.find_first_of(" \t\r\n("));
        return same(query,"select") || same(query,"with") || same(query,"insert") ||
               same(query,"update") || same(query,"delete") || same(query,"merge") ? stop : 0;
    }

    bool has_literal() const { return literal; }
    bool uncertain() const { return !branches.empty() && branches.back().unknown; }
    bool boundary() const { return terminates; }
    bool active() const { return branches.empty() || branches.back().active; }
    size_t depth() const { return branches.size(); }
    bool nested() const { return !branches.empty(); }

    // Probe for literal guards without committing to a branch. If one is
    // present, the real scan tracks even an earlier, dynamic outer guard.
    size_t command(Text s,bool probe) {
        terminates=false;
        if (!probe && !literal && !opaque) return 0;
        if (s.starts_with("\\\\")) return (probe || enabled) ? 2 : 0;
        size_t end=s.find_first_of(" \t\r\n\\",1);
        if (end==Text::npos) end=s.size();
        Text cmd=s.substr(1,end-1);
        size_t stop=boundary(s,end,cmd);
        Text arg=s.substr(end,stop-end);
        while (!arg.empty() && (arg.front()==' ' || arg.front()=='\t')) arg.remove_prefix(1);
        while (!arg.empty() && (arg.back()==' ' || arg.back()=='\t')) arg.remove_suffix(1);
        bool yes=same(arg,"true") || same(arg,"on") || same(arg,"yes") || arg=="1";
        bool no=same(arg,"false") || same(arg,"off") || same(arg,"no") || arg=="0";
        if (probe) {
            if (cmd=="if" && (yes || no)) literal=true;
            if (s.substr(0,stop).find("\\if",1)!=Text::npos) opaque=true;
            return stop;
        }
        if (cmd=="if" && literal) enabled=true;
        // Keep shell text and quoted arguments opaque even when the only
        // apparent condition is inside an argument. No command is executed.
        if (!enabled) return s.substr(0,stop).find("\\if",1)!=Text::npos ? stop : 0;
        terminates=active() && (cmd=="g" || cmd=="gx" || cmd=="gset" || cmd=="gexec" || cmd=="parse");
        // Stray directives do not create a branch or change surrounding SQL.
        if (!nested() && cmd!="if") return stop;
        if (cmd=="endif") branches.pop_back();
        else if (cmd=="if" || cmd=="elif" || cmd=="else") {
            if (cmd=="if") branches.push_back({false,active(),uncertain()});
            auto& top=branches.back();
            if (cmd=="else") { yes=true; no=false; }
            if (top.available && !yes && !no) top.unknown=true;
            top.active=top.available && yes;
            top.available=top.available && no;
        }
        return stop;
    }
};
}
