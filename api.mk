# Optional FFI library. Keep the C entry points separate from the CLI archive.
ifeq ($(shell uname -s),Darwin)
API_LIB = $(OUT)/libcodetree.dylib
API_LINK = -dynamiclib -Wl,-install_name,@rpath/libcodetree.dylib -Wl,-compatibility_version,1 -Wl,-current_version,1 '-Wl,-exported_symbol,_ct_*'
API_RPATH = -Wl,-rpath,@loader_path
# Prefer the native interpreter when PATH points at a Rosetta installation.
API_PYTHON ?= /usr/bin/python3
else
API_LIB = $(OUT)/libcodetree.so
API_LINK = -shared -Wl,--version-script=include/code_tree.map
API_RPATH = '-Wl,-rpath,$$ORIGIN'
API_PYTHON ?= python3
endif

.PHONY: api test-api test-api-dotnet
api: $(API_LIB)

$(API_LIB): $(OUT)/c_api.o $(OUT)/libcodetree.a api.mk include/code_tree.map
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(API_LINK) $(OUT)/c_api.o $(OUT)/libcodetree.a -o $@

$(OUT)/api-test: qa/c_api.c include/code_tree.h $(API_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Iinclude $< $(LDFLAGS) -L$(OUT) -lcodetree $(API_RPATH) -o $@

# The instrumented shared object needs a sanitizer host. Use the C test alone
# for those builds so no sanitizer is injected into the system Python process.
test-api: $(OUT)/api-test $(OUT)/code-tree
	$(API_PYTHON) -B qa/c_api.py $< $(if $(findstring -fsanitize,$(CXXFLAGS)),,$(API_LIB))
ifeq ($(findstring -fsanitize,$(CXXFLAGS)),)
	$(API_PYTHON) -B qa/flow_api.py $(API_LIB) $(OUT)/code-tree
endif

test-api-dotnet: $(OUT)/api-test
	# Keep long-lived compiler servers from inheriting a parallel make job pipe.
	dotnet build qa/dotnet/Smoke.csproj --disable-build-servers --artifacts-path $(abspath $(OUT))/dotnet -c Release
	$(API_PYTHON) -B qa/c_api.py $< $(API_LIB) $(OUT)/dotnet/bin/Smoke/release/Smoke.dll

-include $(OUT)/c_api.d

# A relocatable consumer directory for the host OS and architecture.
LANGUAGE_EXAMPLES := steps peg go_rules jbc padis mt103 pnr
SDK_SOURCES := sdk/select_blocks.c $(addprefix sdk/,$(addsuffix .c,$(LANGUAGE_EXAMPLES)))
SDK_GUIDES := docs/extension-tutorial.md docs/extension-agents.md docs/language-plugins.md docs/sector-languages.md
.PHONY: sdk test-sdk
sdk: $(API_LIB) include/code_tree.h $(SDK_SOURCES) docs/sdk.md $(SDK_GUIDES)
	mkdir -p $(OUT)/sdk/include $(OUT)/sdk/lib $(OUT)/sdk/examples
	cp include/code_tree.h $(OUT)/sdk/include/
	cp $(API_LIB) $(OUT)/sdk/lib/
	cp $(SDK_SOURCES) $(OUT)/sdk/examples/
	cp $(SDK_GUIDES) $(OUT)/sdk/
	cp docs/sdk.md $(OUT)/sdk/README.md

test-sdk: sdk
	$(API_PYTHON) -B qa/sdk.py $(OUT)/sdk "$(CC)"

.PHONY: language-examples
language-examples: $(addprefix $(OUT)/plugins/,$(addsuffix .so,$(LANGUAGE_EXAMPLES)))

$(OUT)/plugins/%.so: sdk/%.c include/code_tree.h
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -fPIC -Wall -Wextra -Wpedantic -Iinclude $(SHARED) $< -o $@

$(OUT)/language-api-test: qa/language_api.c include/code_tree.h $(API_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Iinclude $< $(LDFLAGS) -L$(OUT) -lcodetree $(API_RPATH) -o $@

.PHONY: test-languages
test-languages: check-gallery $(OUT)/language-api-test
	python3 -B qa/language_plugins.py $(OUT)/code-tree $(OUT)/plugins $(OUT)/language-api-test
	python3 -B qa/steps.py $(OUT)/code-tree $(OUT)/plugins/steps.so
	python3 -B qa/sector_languages.py $(OUT)/code-tree $(OUT)/plugins

COMPILER_INPUTS ?= out/compiler-inputs
.PHONY: analyze-compilers
analyze-compilers: all language-examples
	python3 -B qa/compiler_plugins.py $(OUT)/code-tree "$(COMPILER_INPUTS)" $(if $(filter 1,$(FETCH)),--fetch)
ifneq ($(strip $(RATTLE_ROOT)),)
analyze-compilers: analyze-rattle
endif

# The upstream tree is supplied explicitly. No compiler bootstrap or downloads.
.PHONY: analyze-rattle
analyze-rattle: all
	@test -n "$(RATTLE_ROOT)" || { echo 'Set RATTLE_ROOT to the anthropics/rattle checkout' >&2; exit 1; }
	python3 -B qa/rattle_reference_checks.py $(OUT)/code-tree "$(RATTLE_ROOT)"
	python3 -B qa/rattle_compiler.py $(OUT)/code-tree "$(RATTLE_ROOT)" $(if $(RATTLE_SNAPSHOT),--compiler-snapshot "$(RATTLE_SNAPSHOT)")

# Reuse a supplied corpus. Optional earlier CLIs must read the same sources.
DOMAIN_INPUTS ?= out/domain-inputs
LANGUAGE_SOURCE ?= src
.PHONY: analyze-languages
analyze-languages: all
	python3 -B qa/language_rounds.py "$(LANGUAGE_SOURCE)" "$(COMPILER_INPUTS)" "$(DOMAIN_INPUTS)" $(if $(LANGUAGE_BASELINE),"$(LANGUAGE_BASELINE)") $(OUT)/code-tree

# Build an inspectable source map without overwriting a previous snapshot.
CORE_MAP ?= $(OUT)/core-map
.PHONY: map-core
map-core: all
	$(OUT)/code-tree build src "$(CORE_MAP)" --semantic --incremental --segmented --docs
	$(OUT)/code-tree verify "$(CORE_MAP)"

# Build separate project maps. Keep the graph and the expected source locations independent.
OPEN_PROJECTS ?= out/open-projects
OPEN_MAPS ?= $(OUT)/open-maps
.PHONY: map-open
map-open: all
	python3 -B qa/open_corpus.py $(OUT)/code-tree "$(OPEN_PROJECTS)" "$(OPEN_MAPS)"
	python3 -B qa/open_sites.py "$(OPEN_MAPS)" "$(OPEN_PROJECTS)" --cli $(OUT)/code-tree --check

.PHONY: check-gallery update-gallery
check-gallery: all language-examples
	python3 -B qa/gallery.py $(OUT)/code-tree $(OUT)/plugins

update-gallery: all language-examples
	python3 -B qa/gallery.py $(OUT)/code-tree $(OUT)/plugins --write

# The pinned corpus and the current checkout work offline. Additional
# compiler trees are opt-in. Every invocation needs a fresh output root.
COMPILER_MAPS ?= $(OUT)/compiler-maps
.PHONY: map-compilers
map-compilers: all
	python3 -B qa/compiler_maps.py --core "$(LANGUAGE_SOURCE)" --compilers "$(COMPILER_INPUTS)" --maps "$(COMPILER_MAPS)" $(if $(RESEARCH_ROOT),--research "$(RESEARCH_ROOT)") $(if $(LUAU_ROOT),--luau "$(LUAU_ROOT)") $(if $(LANGUAGE_BASELINE),"$(LANGUAGE_BASELINE)") $(OUT)/code-tree

# Use the interpreter matching the host ABI. A previous CLI is optional.
.PHONY: test-release
test-release: all api
	$(API_PYTHON) -B qa/release.py $(OUT)/code-tree --library $(API_LIB) $(if $(RELEASE_BEFORE),--before "$(RELEASE_BEFORE)")

# Package only named runtime artifacts, never the surrounding build directory.
.PHONY: package-release
package-release: test-release test-sdk local local-lite grammar-packs
	$(API_PYTHON) -B qa/package_release.py $(OUT) $(notdir $(API_LIB)) \
		$(addprefix grammars/,$(addsuffix .so,$(PACKS))) \
		$(addprefix sdk/examples/,$(notdir $(SDK_SOURCES))) $(addprefix sdk/,$(notdir $(SDK_GUIDES)))

# Offline site comparison between two graphs of the same Rattle compiler input.
$(OUT)/rattle-sites: qa/rattle_sites.cpp $(OUT)/libcodetree.a
	$(CXX) $(CXXFLAGS) $(FLAGS) $^ $(DL) -o $@
