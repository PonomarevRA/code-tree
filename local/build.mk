# Keep the runtime and generated grammars out of libcodetree.a and the normal CLI.
TS_ROOT = out/tree-sitter
TS_OUT = $(OUT)/local
ts_dir = $(TS_ROOT)/$(1)-$(shell awk '$$1=="$(1)" {print $$4}' local/sources.lock)
TS_RUNTIME := $(call ts_dir,runtime)/lib
TS_INCLUDES = -I$(TS_RUNTIME)/include

.PHONY: local-deps local test-local
local-deps:
	sh local/fetch.sh

local: $(OUT)/code-tree-local
	cp $(TS_ROOT)/NOTICES.txt $(OUT)/code-tree-local.NOTICES.txt

test-local: local all language-examples
	python3 -B qa/language_plugins.py $(OUT)/code-tree $(OUT)/plugins - $(OUT)/code-tree-local
	python3 -B qa/comments_local.py $(OUT)/code-tree-local $(OUT)/code-tree
	python3 -B qa/local.py $(OUT)/code-tree-local $(OUT)/code-tree
	python3 -B qa/contract_matrix.py $(OUT)/code-tree $(OUT)/code-tree-local
	python3 -B qa/kernel.py $(OUT)/code-tree $(OUT)/code-tree-local
	python3 -B qa/token_edits.py $(OUT)/code-tree-local $(OUT)/code-tree
	python3 -B qa/watch.py $(OUT)/code-tree-local

$(TS_ROOT)/%/.ready:
	@echo 'Missing Tree-sitter sources. Run make local-deps first.' >&2
	@exit 1

$(TS_OUT)/runtime.o: $(call ts_dir,runtime)/.ready local/sources.lock
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -fPIC -O2 $(TS_INCLUDES) -I$(TS_RUNTIME)/src -c $(TS_RUNTIME)/src/lib.c -o $@

# The TS and TSX parsers share the same upstream archive.
define grammar
TS_OBJECTS += $(TS_OUT)/$(1)-$(2).o
$(TS_OUT)/$(1)-$(2).o: $(call ts_dir,$(3))/.ready local/sources.lock
	mkdir -p $$(@D)
	$$(CC) $$(CPPFLAGS) $$(CFLAGS) -std=gnu11 -fPIC -O2 -I$(call ts_dir,$(3))$(4)/src -c $(call ts_dir,$(3))$(4)/src/$(2).c -o $$@
endef
$(foreach lang,c cpp java javascript python csharp yaml toml objc metal,$(eval $(call grammar,$(lang),parser,$(lang))))
$(foreach lang,cpp javascript python csharp yaml toml metal,$(eval $(call grammar,$(lang),scanner,$(lang))))
$(foreach lang,typescript tsx,$(foreach src,parser scanner,$(eval $(call grammar,$(lang),$(src),typescript,/$(lang)))))

$(foreach src,parser scanner,$(eval $(call grammar,markdown,$(src),markdown,/tree-sitter-markdown)))
$(eval $(call grammar,helm,parser,helm,/dialects/helm))

LOCAL_OBJECTS = $(addprefix $(TS_OUT)/,main.o syntax.o outline.o changes.o watch.o)
$(TS_OUT)/%.o: local/%.cpp $(call ts_dir,runtime)/.ready local/sources.lock
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -Isrc $(TS_INCLUDES) -c $< -o $@

$(OUT)/code-tree-local: $(LOCAL_OBJECTS) $(TS_OUT)/grammars.o $(OUT)/libcodetree.a $(TS_OUT)/runtime.o $(TS_OBJECTS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(WATCH_LIBS) $(DL) -o $@

# Each pack contains only grammar definitions. The process owns one runtime.
ifeq ($(shell uname -s),Darwin)
WATCH_LIBS = -framework CoreServices -framework CoreFoundation
endif
P = $(OUT)/grammars
PACKS = web systems java dotnet python documents apple
web = javascript typescript tsx
systems = c cpp
java = java
dotnet = csharp
python = python
documents = yaml toml markdown helm
apple = objc metal

$(TS_OUT)/lite.o: local/grammars.cpp $(call ts_dir,runtime)/.ready local/sources.lock
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -DCT_LITE -Isrc $(TS_INCLUDES) -c $< -o $@

$(OUT)/code-tree-local-lite: $(LOCAL_OBJECTS) $(TS_OUT)/lite.o $(OUT)/libcodetree.a $(TS_OUT)/runtime.o
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(WATCH_LIBS) $(DL) -o $@

.PHONY: local-lite grammar-packs test-packs
local-lite: $(OUT)/code-tree-local-lite
	cp $(TS_ROOT)/NOTICES.txt $(OUT)/code-tree-local-lite.NOTICES.txt

define pack
.PHONY: pack-$(1)
pack-$(1): $(P)/$(1).so
$(P)/$(1).so: $(foreach lang,$($(1)),$(filter $(TS_OUT)/$(lang)-%,$(TS_OBJECTS)))
	mkdir -p $$(@D)
	$$(CC) $$(CFLAGS) $$(LDFLAGS) $$(SHARED) $$^ -o $$@
endef
$(foreach group,$(PACKS),$(eval $(call pack,$(group))))
grammar-packs: $(addprefix pack-,$(PACKS))
	cp $(TS_ROOT)/NOTICES.txt $(P)/NOTICES.txt

test-packs: local local-lite grammar-packs all
	python3 -B qa/packs.py $(OUT)

-include $(LOCAL_OBJECTS:.o=.d) $(TS_OUT)/grammars.d $(TS_OUT)/lite.d
