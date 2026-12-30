#pragma once
#include "facts.hpp"
#include "wire.hpp"

namespace ct {
// Only fixed parser labels and one-based UTF-16 coordinates may cross this
// boundary. Never forward a parser message, token or directive body.
struct SourceFailure : std::invalid_argument {
    Id line,column;
    SourceFailure(const char* label,Id row,Id col)
        :std::invalid_argument(label),line(row),column(col) {}

    // An unknown module record kind is inert for old binders. The normal
    // summary carries this diagnostic across updates, without a new ABI.
    Facts rejected() const {
        Writer record;
        record.text("diagnostic-v1");
        record.text(what());
        record.number(line);
        record.number(column);
        Facts failed;
        failed.errors=1;
        failed.modules=std::move(record.data);
        return failed;
    }
};
}
