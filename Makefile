CXXFLAGS ?= -O3 -DNDEBUG
ifeq ($(shell uname -s),Darwin)
SHARED = -dynamiclib
else
SHARED = -shared
DL = -ldl
endif
# The checksum worker also needs thread linkage on pre-2.34 glibc.
ifeq ($(shell uname -s),Linux)
override CXXFLAGS += -pthread
endif
FLAGS = -Isrc -fPIC -std=c++20 -Wall -Wextra -Wpedantic -MMD -MP
OUT ?= out/native
OBJECTS = $(addprefix $(OUT)/,build.o input_summary.o languages/registry.o languages/extension.o structure.o structure_braces.o structure_basic.o jumps.o structure_python.o test_frameworks.o boards.o \
    devicetree.o hdl.o vhdl.o design.o kicad.o blender.o \
    embedded.o firmware.o devices.o pio.o symbol_index.o stable_id.o \
    summary_codec.o edge_patch.o binding_index.o selective.o documentation.o swift.o \
    archive.o archive_vacuum.o archive_session.o profile_store.o profile_graph.o profile_scan.o templates.o ir.o ir/jit.o ir/mlir.o assembly.o infer.o lisp/reader.o lisp/analyze.o lisp/bind.o lisp/imports.o tech_docs.o grammar_formats.o regex.o regex_hosts.o fragments/detect.o fragments/data.o fragments/web_script.o query_literals.o host_literals.o json_path.o xml_queries.o contracts/solc.o contracts/source.o contracts/rust.o contracts/cairo.o contracts/ton.o contracts/evm.o rattle/language.o rattle/antt.o proof/language.o documents.o document_links.o tex.o bibtex.o ant.o grammar_hints.o generated.o grammar.o \
    apple.o context.o modules.o projects.o preprocess.o objects.o \
    blocks.o fact_store.o ingest.o native_tokens.o pipeline/input.o pipeline/resolve.o pipeline/metadata.o \
    pipeline/publish.o modern.o scripts.o markup.o business.o extra.o \
    java.o erlang.o shell.o codec.o query.o graph/redundancy.o graph/motifs.o graph/motifs_chains.o graph/proof_slice.o impact.o impact_changes.o snapshot.o graph/insertion.o graph/insert_writer.o \
    trace/csharp.o trace/source.o trace/query.o trace/report.o \
    csharp.o python.o)

.PHONY: all test
all: $(OUT)/code-tree

$(OUT)/code-tree: $(OUT)/main.o $(OUT)/libcodetree.a
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(DL) -o $@

# A fresh archive keeps incremental and clean links in the same object order.
$(OUT)/libcodetree.a: $(OBJECTS) Makefile
	$(AR) rcs $@.tmp $(OBJECTS)
	mv -f $@.tmp $@

$(OUT)/%.o: src/%.cpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -c $< -o $@

$(OUT)/flow-local-test: qa/flow_local.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/codec-test: qa/codec.cpp $(OUT)/codec.o
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/cache-pages-test: qa/cache_pages.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/graph-ranges-test: qa/graph_ranges.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/redundancy-fixture: qa/redundancy_fixture.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) $(LDFLAGS) $^ -o $@

$(OUT)/motifs-fixture: qa/motifs_fixture.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) $(LDFLAGS) $^ -o $@

.PHONY: test-motifs test-proof-slice
test-motifs: all $(OUT)/redundancy-fixture $(OUT)/motifs-fixture
	python3 -B qa/motifs.py $(OUT)/code-tree
	python3 -B qa/motifs_oracle.py $(OUT)/code-tree

test-proof-slice: all $(OUT)/redundancy-fixture
	python3 -B qa/proof_slice.py $(OUT)/code-tree
	python3 -B qa/graph_reports.py $(OUT)/code-tree

.PHONY: test-redundancy
test-redundancy: all $(OUT)/redundancy-fixture
	python3 -B qa/redundancy.py $(OUT)/code-tree $(OUT)/redundancy-fixture

$(OUT)/archive-lock-test: qa/archive_lock.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/archive-pages-test: qa/archive_pages.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/stream-test: qa/stream.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/projects-test: qa/projects.cpp $(OUT)/projects.o
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/symbols-test: qa/symbols.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/postings-test: qa/postings.cpp src/resolution/postings.hpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $< $(OUT)/libcodetree.a -o $@

$(OUT)/posting-ranges-test: qa/posting_ranges.cpp src/resolution/postings.hpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $< $(OUT)/libcodetree.a -o $@

$(OUT)/edge-test: qa/edge_patch.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

$(OUT)/token-ranges-test: qa/token_ranges.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) $(LDFLAGS) $^ -o $@

# Verification is opt-in. Ordinary builds and the native tests do not require AnTT.
ANTT ?= $(if $(wildcard out/verification/antt),out/verification/antt,antt)
.PHONY: test-antt
test-antt: all
	python3 -B qa/antt.py $(OUT)/code-tree "$(ANTT)"
	python3 -B qa/antt_changes.py $(OUT)/code-tree "$(ANTT)"

$(OUT)/scratch-test: qa/scratch.cpp src/storage/scratch.hpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) $(LDFLAGS) $< -o $@

$(OUT)/publish-directory-test: qa/publish_directory.cpp src/archive/io.hpp | $(OUT)/code-tree
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) $(LDFLAGS) $< -o $@

.PHONY: test-io
test-io: all $(OUT)/scratch-test $(OUT)/publish-directory-test
	$(OUT)/publish-directory-test
	$(OUT)/scratch-test
	python3 -B qa/snapshot_io.py $(OUT)/code-tree
	python3 -B qa/archive_io.py $(OUT)/code-tree

test: all test-io test-languages test-redundancy test-motifs test-proof-slice $(OUT)/graph-ranges-test $(OUT)/archive-lock-test $(OUT)/cache-pages-test $(OUT)/archive-pages-test $(OUT)/token-ranges-test $(OUT)/symbols-test $(OUT)/postings-test $(OUT)/posting-ranges-test $(OUT)/edge-test $(OUT)/codec-test $(OUT)/stream-test $(OUT)/projects-test $(OUT)/flow-local-test
	$(OUT)/flow-local-test
	python3 -B qa/trace.py $(OUT)/code-tree
	python3 -B qa/trace_linq.py $(OUT)/code-tree
	python3 -B qa/token_ranges.py $(OUT)/token-ranges-test
	$(OUT)/cache-pages-test
	$(OUT)/symbols-test
	$(OUT)/postings-test
	$(OUT)/posting-ranges-test
	$(OUT)/edge-test
	$(OUT)/projects-test
	python3 -B qa/brace_rounds.py $(OUT)/code-tree
	python3 -B qa/script_rounds.py $(OUT)/code-tree
	python3 -B qa/domain_rounds.py $(OUT)/code-tree
	python3 -B qa/language_v1.py $(OUT)/code-tree
	python3 -B qa/brace_v1.py $(OUT)/code-tree
	python3 -B qa/native_v1.py $(OUT)/code-tree
	python3 -B qa/universal_v1.py $(OUT)/code-tree
	python3 -B qa/release.py $(OUT)/code-tree
	python3 -B qa/nontext.py $(OUT)/code-tree
	python3 -B qa/input_summary.py $(OUT)/code-tree
	python3 -B qa/comments.py $(OUT)/code-tree
	python3 -B qa/comments_braces.py $(OUT)/code-tree
	python3 -B qa/comments_scripts.py $(OUT)/code-tree
	python3 -B qa/comments_markup.py $(OUT)/code-tree
	python3 -B qa/documentation.py $(OUT)/code-tree
	python3 -B qa/docs_families.py $(OUT)/code-tree
	python3 -B qa/compiler_pycs_next.py $(OUT)/code-tree
	python3 -B qa/compiler_braces_next.py $(OUT)/code-tree
	python3 -B qa/universal_next.py $(OUT)/code-tree
	python3 -B qa/inference.py $(OUT)/code-tree
	python3 -B qa/inference_next.py $(OUT)/code-tree
	python3 -B qa/inference_i7.py $(OUT)/code-tree
	python3 -B qa/lisp.py $(OUT)/code-tree
	python3 -B qa/probabilistic.py $(OUT)/code-tree
	python3 -B qa/archive.py $(OUT)/code-tree
	python3 -B qa/cpp_dispatch.py $(OUT)/code-tree
	python3 -B qa/cpp_compiler.py $(OUT)/code-tree
	python3 -B qa/graph_ranges.py $(OUT)/code-tree $(OUT)/graph-ranges-test
	python3 -B qa/archive_lock.py $(OUT)/code-tree $(OUT)/archive-lock-test
	python3 -B qa/dedup_pages.py $(OUT)/code-tree
	python3 -B qa/vacuum.py $(OUT)/code-tree
	python3 -B qa/storage_next.py $(OUT)/code-tree $(OUT)/archive-pages-test
	python3 -B qa/extra_next.py $(OUT)/code-tree
	python3 -B qa/scripts_next.py $(OUT)/code-tree
	python3 -B qa/luau.py $(OUT)/code-tree
	python3 -B qa/business_next.py $(OUT)/code-tree
	python3 -B qa/csharp_modern.py $(OUT)/code-tree
	python3 -B qa/runtime_index.py $(OUT)/code-tree
	python3 -B qa/atlas_semantic_gaps.py $(OUT)/code-tree
	python3 -B qa/csharp_dispatch.py $(OUT)/code-tree
	python3 -B qa/csharp_rebinding.py $(OUT)/code-tree
	python3 -B qa/member_summaries.py $(OUT)/code-tree
	python3 -B qa/insertion.py $(OUT)/code-tree
	python3 -B qa/typed_rebinding.py $(OUT)/code-tree
	python3 -B qa/edge_blocks.py $(OUT)/code-tree
	python3 -B qa/edge_addresses.py $(OUT)/code-tree
	python3 -B qa/template_ir.py $(OUT)/code-tree
	python3 -B qa/llvm_ir.py $(OUT)/code-tree
	python3 -B qa/mlir.py $(OUT)/code-tree
	python3 -B qa/jit.py $(OUT)/code-tree
	python3 -B qa/assembly.py $(OUT)/code-tree
	python3 -B qa/formats.py $(OUT)/code-tree
	python3 -B qa/languages.py $(OUT)/code-tree
	python3 -B qa/embedded.py $(OUT)/code-tree
	python3 -B qa/boards.py $(OUT)/code-tree
	python3 -B qa/hdl.py $(OUT)/code-tree
	python3 -B qa/design.py $(OUT)/code-tree
	python3 -B qa/impact.py $(OUT)/code-tree
	python3 -B qa/changed_files.py $(OUT)/code-tree
	python3 -B qa/frameworks.py $(OUT)/code-tree
	python3 -B qa/scan_pool.py $(OUT)/code-tree
	python3 -B qa/pages_check.py $(OUT)/code-tree
	python3 -B qa/checkpoints.py $(OUT)/code-tree
	python3 -B qa/indirection.py $(OUT)/code-tree
	python3 -B qa/relative.py $(OUT)/code-tree
	python3 -B qa/consumer_index.py $(OUT)/code-tree
	python3 -B qa/segmented.py $(OUT)/code-tree
	python3 -B qa/dependencies_check.py $(OUT)/code-tree
	python3 -B qa/selection.py $(OUT)/code-tree
	python3 -B qa/dispatch_scope.py $(OUT)/code-tree
	python3 -B qa/structure.py $(OUT)/code-tree
	python3 -B qa/goto.py $(OUT)/code-tree
	python3 -B qa/preprocess.py $(OUT)/code-tree
	python3 -B qa/objects.py $(OUT)/code-tree
	python3 -B qa/context.py $(OUT)/code-tree
	$(OUT)/codec-test
	$(OUT)/stream-test
	python3 -B qa/csharp_limits.py $(OUT)/code-tree
	python3 -B qa/tech_docs.py $(OUT)/code-tree
	python3 -B qa/grammar_formats.py $(OUT)/code-tree
	python3 -B qa/grammar_integration.py $(OUT)/code-tree
	python3 -B qa/query_literals.py $(OUT)/code-tree
	python3 -B qa/fragments.py $(OUT)/code-tree
	python3 -B qa/contracts.py $(OUT)/code-tree
	python3 -B qa/rust_contracts.py $(OUT)/code-tree
	python3 -B qa/cairo_ton.py $(OUT)/code-tree
	python3 -B qa/evm_artifacts.py $(OUT)/code-tree
	python3 -B qa/contract_dispatch.py $(OUT)/code-tree
	python3 -B qa/rattle.py $(OUT)/code-tree
	python3 -B qa/rattle_calls.py $(OUT)/code-tree
	python3 -B qa/proof_languages.py $(OUT)/code-tree
	python3 -B qa/lean_imports.py $(OUT)/code-tree
	python3 -B qa/lean_additive.py $(OUT)/code-tree
	python3 -B qa/lean_commands.py $(OUT)/code-tree
	python3 -B qa/lean_parents.py $(OUT)/code-tree
	python3 -B qa/lean_extensional.py $(OUT)/code-tree
	python3 -B qa/lean_receivers.py $(OUT)/code-tree
	python3 -B qa/lean_locals.py $(OUT)/code-tree
	python3 -B qa/science_tex.py $(OUT)/code-tree
	python3 -B qa/regex_patterns.py $(OUT)/code-tree
	python3 -B qa/regex_reference.py $(OUT)/code-tree
	python3 -B qa/xml_queries.py $(OUT)/code-tree
	python3 -B qa/check.py $(OUT)/code-tree
	python3 -B qa/query_pages.py $(OUT)/code-tree
	python3 -B qa/extra.py $(OUT)/code-tree
	python3 -B qa/native_c.py $(OUT)/code-tree
	python3 -B qa/shell.py $(OUT)/code-tree
	python3 -B qa/erlang.py $(OUT)/code-tree
	python3 -B qa/java.py $(OUT)/code-tree
	python3 -B qa/ts.py $(OUT)/code-tree
	python3 -B qa/ts_rebinding.py $(OUT)/code-tree
	python3 -B qa/script_callbacks.py $(OUT)/code-tree
	python3 -B qa/mono.py $(OUT)/code-tree
	python3 -B qa/language_matrix.py $(OUT)/code-tree > $(OUT)/matrix.json
	python3 -B qa/blocks.py $(OUT)/code-tree 1536 > $(OUT)/pages.json
	python3 -B qa/modern.py $(OUT)/code-tree
	python3 -B qa/scripts.py $(OUT)/code-tree
	python3 -B qa/perl_literals.py $(OUT)/code-tree
	python3 -B qa/psql_xml.py $(OUT)/code-tree
	python3 -B qa/markup.py $(OUT)/code-tree
	python3 -B qa/business.py $(OUT)/code-tree
	python3 -B qa/stream.py $(OUT)/code-tree

-include $(OBJECTS:.o=.d) $(OUT)/main.d

$(OUT)/scale: qa/scale.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(LDFLAGS) $^ -o $@

ifneq ($(filter package-release local local-lite grammar-packs pack-% local-deps test-local test-packs %/code-tree-local %/code-tree-local-lite,$(MAKECMDGOALS)),)
include local/build.mk
endif

$(OUT)/edit-calls: qa/edit_calls.cpp $(OUT)/libcodetree.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $< $(OUT)/libcodetree.a -o $@

-include api.mk
