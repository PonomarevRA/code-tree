#include "business_abap.hpp"
#include "business_bsl.hpp"
#include "business_queries.hpp"

namespace ct {
// Route by the final path component only. No database or project code is run.
std::string business_provider(std::string_view path) {
    auto dot=path.rfind('.');
    if (dot==path.npos || path.size()-dot>9) return {};
    auto ext=business::fold(path.substr(dot));
    if (ext==".bsl") return "native-bsl";
    if (ext==".os") return "native-oscript";
    if (ext==".1cquery" || ext==".1cq" || ext==".sdbl") return "native-1cquery";
    if (ext==".abap") return "native-abap";
    if (ext==".sql") return "native-sql";
    if (ext==".graphql" || ext==".gql") return "native-graphql";
    return {};
}

// Stop at file boundaries. Never return partial declarations from malformed input.
Facts scan_business(const File& file) {
    using namespace business;
    auto provider=business_provider(file.path);
    if (provider.empty()) throw std::invalid_argument("unsupported business language");
    try {
        Output out(file,provider);
        if (provider=="native-bsl" || provider=="native-oscript")
            bsl(file,Tokens(file.text,Dialect::bsl),out);
        else if (provider=="native-1cquery") QueryPacket(Tokens(file.text,Dialect::query),out).run(UINT32_MAX);
        else if (provider=="native-abap") Abap(Tokens(file.text,Dialect::abap),out).run();
        else if (provider=="native-sql") Sql(Tokens(file.text,Dialect::sql),out).run();
        else graphql(Tokens(file.text,Dialect::graphql),out);
        return out.finish();
    } catch (const SourceFailure& error) {
        return error.rejected();
    } catch (const Invalid&) {
        Facts error;
        error.errors=1;
        return error;
    }
}
}
