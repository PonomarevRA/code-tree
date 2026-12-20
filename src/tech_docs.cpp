#include "tech/asciidoc.hpp"
#include "tech/org.hpp"
#include "tech/rst.hpp"
#include "tech/typst.hpp"

namespace ct::documents {
// A reader's state spans lines but belongs to this one file only. Import
// lookup happens after all declarations, including later ones, are known.
void tech_docs(const File& file,Output& out,View provider) {
    tech::Outline outline(file,out,provider);
    Lines lines(file.text);
    if (provider=="native-typst") {
        tech::Typst reader(outline);
        while (!lines.rest.empty()) reader.scan(trim(lines.next()));
    } else if (provider=="native-asciidoc") {
        tech::AsciiDoc reader(outline);
        while (!lines.rest.empty()) reader.scan(lines.next(),lines);
    } else if (provider=="native-org") {
        tech::Org reader(outline);
        while (!lines.rest.empty()) reader.scan(lines.next());
    } else if (provider=="native-rst") {
        tech::Rst reader(outline);
        while (!lines.rest.empty()) reader.scan(lines.next(),lines);
    }
    outline.finish();
}
}
