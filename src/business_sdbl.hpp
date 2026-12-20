#pragma once
#include "business_tokens.hpp"

namespace ct::business {
// A temporary name is valid from INTO to DROP in one query packet. Distinct
// generations need distinct resolver keys even when their names coincide.
class QueryPacket {
    const Tokens& ts;
    Output& out;
    String scope;
    Names metadata_seen;
    std::unordered_map<String,size_t> live;

    // A data source may expose many tables and cube dimensions. Keep
    // the complete table path, including its cube, to prevent collisions.
    size_t external_end(size_t i) const {
        if (ts.at(i+3)!="." || ts.at(i+5)!="." || !ts.word(i+6)) return none;
        auto kind=ts.at(i+4);
        if (kind=="таблица" || kind=="table") return i+6;
        if ((kind=="куб" || kind=="cube") && ts.at(i+7)=="." && ts.at(i+9)=="." &&
            (ts.at(i+8)=="таблицаизмерения" || ts.at(i+8)=="dimensiontable") && ts.word(i+10))
            return i+10;
        return none;
    }

    // Anchor an external source at its first mention. Virtual table names
    // and parameters still refer to the same metadata object.
    void source(Id caller,size_t i) {
        static const Names metadata{"справочник","документ","перечисление","журналдокументов",
            "регистрсведений","регистрнакопления","регистрбухгалтерии","регистррасчета",
            "плансчетов","планвидовхарактеристик","планвидоврасчета","бизнеспроцесс","задача",
            "критерийотбора","планобмена","последовательность",
            "catalog","document","enum","documentjournal","informationregister","accumulationregister",
            "accountingregister","calculationregister","chartofaccounts","chartofcharacteristictypes",
            "chartofcalculationtypes","businessprocess","task","filtercriterion","exchangeplan","sequence"};
        while (ts.at(i)=="(") ++i;
        if (!ts.word(i) || ts.at(i)=="выбрать" || ts.at(i)=="select") return;
        auto& t=ts[i];
        if (auto found=live.find(t.key);found!=live.end() && ts.at(i+1)!=".") {
            out.site(caller,t,t.raw,"reads:"+scope+std::to_string(found->second));
        } else if (ts.at(i+1)=="." && ts.word(i+2)) {
            size_t last=i+2;
            if (t.key=="внешнийисточникданных" || t.key=="externaldatasource") last=external_end(i);
            else if (!metadata.contains(t.key)) return;
            if (last==none || (last>i+2 && ts.at(last+1)==".")) return;
            String name(t.raw);
            for (size_t j=i+2;j<=last;j+=2) {
                name+=".";
                name+=ts[j].raw;
            }
            String key="reads:"+scope+fold(name);
            if (metadata_seen.insert(key).second)
                out.declare(out.node(t,name,"external-table"),key);
            out.site(caller,t,name,key);
        }
    }

    // INTO creates one target until an explicit DROP. A repeated INTO
    // without a DROP keeps the same identity for compatibility.
    void put(Id caller,size_t i) {
        if (!ts.word(i) || ts.at(i+1)==".") return;
        auto& t=ts[i];
        auto [it,added]=live.try_emplace(t.key,i);
        String key=scope+std::to_string(it->second);
        if (added) {
            Id id=out.node(t,t.raw,"temporary-table");
            out.declare(id,"reads:"+key);
            out.declare(id,"writes:"+key);
        }
        out.site(caller,t,t.raw,"writes:"+key);
    }

public:
    QueryPacket(const Tokens& input,Output& output):ts(input),out(output) {}

    // Track each nested source list independently. Commas in function
    // arguments, filters, ordering clauses and projection lists are not FROM.
    void run(Id owner) {
        if (!ts.size()) return;
        scope="1cq:"+out.path()+":"+std::to_string(ts[0].line)+":"+std::to_string(ts[0].column)+":";
        static const Names stop{"где","сгруппировать","имеющие","упорядочить","итоги",
            "индексировать","объединить","where","group","having","order","totals","index","union"};
        Id caller=owner;
        std::vector<bool> sources(1,false);
        for (size_t i=0;i<ts.size();++i) {
            auto k=ts.at(i);
            if (k=="(") { sources.push_back(false); continue; }
            if (k==")") { sources.pop_back(); continue; }
            if (k==";") { caller=owner; sources.back()=false; continue; }
            if (ts.at(i-1)==".") continue;
            if (k=="выбрать" || k=="select") {
                if (caller==UINT32_MAX) caller=out.node(ts[i],ts[i].raw,"query");
                sources.back()=false;
            }
            if ((k=="уничтожить" || k=="drop") && (i==0 || ts.at(i-1)==";") && ts.word(i+1))
                live.erase(ts[i+1].key);
            if (caller==UINT32_MAX) continue;
            if (stop.contains(ts[i].key)) sources.back()=false;
            if (k=="поместить" || k=="into") put(caller,i+1);
            // ADD appends to an existing generation. Never create a table
            // for an unknown name or revive a dropped temporary table.
            if ((k=="добавить" || k=="add") && ts.word(i+1) && live.contains(ts[i+1].key))
                put(caller,i+1);
            if (k=="из" || k=="from") sources.back()=true;
            else if (!sources.back() || (k!="соединение" && k!="join" && k!=",")) continue;
            source(caller,i+1);
        }
    }
};

}
