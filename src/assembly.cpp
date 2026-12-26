#include "assembly/program.hpp"
#include "ir/flow.hpp"

namespace ct::assembly {
// Branch labels and implicit fallthroughs are confined to one function. Calls
// always originate at its entry, even after a conditional or a local label.
class Procedure {
    struct Branch { Id source; View target; Pos pos; };
    std::unordered_map<View,std::vector<Id>> labels;
    std::vector<Branch> branches;
    ir::Flow flow;
    Id current=missing,node=missing;

    // A GAS number or MASM @@ can be declared repeatedly. Select the nearest
    // definition in the requested direction, including a same-line back edge.
    Id destination(const Branch& branch) const {
        auto name=branch.target;
        char direction=0;
        if (name=="@F" || name=="@f" || name=="@B" || name=="@b") {
            direction=(name.back()=='F' || name.back()=='f')?'f':'b';
            name="@@";
        } else if ((name.ends_with('f') || name.ends_with('b')) && decimal(name.substr(0,name.size()-1))) {
            direction=name.back();
            name.remove_suffix(1);
        }
        auto it=labels.find(name);
        if (it==labels.end()) return missing;
        const auto& ids=it->second;
        if (!direction) return ids.size()==1?ids.front():missing;
        auto next=std::upper_bound(ids.begin(),ids.end(),branch.source);
        if (direction=='f') return next==ids.end()?missing:*next;
        return next==ids.begin()?missing:*std::prev(next);
    }

public:
    Id owner=missing;
    View function;
    bool locked=false;

    // Register targets in listing order, without exposing branch labels as
    // callable symbols. Consecutive labels can share a fallthrough path.
    void label(Id id,View name) {
        auto block=flow.block(id);
        if (current!=missing) flow.fallthrough(current,block);
        labels[name].push_back(block);
        current=block;
        node=id;
    }

    // A branch after a return starts a disconnected chain even if the
    // assembler did not name a new basic block at that address.
    void transfer(Transfer site,Pos pos) {
        if (!site.target.empty()) {
            if (current==missing) current=flow.block(node);
            branches.push_back({current,site.target,pos});
        }
        if (site.action!=Action::conditional) current=missing;
    }

    // Delay all references until duplicate labels and forward targets are known.
    void finish(Output& out) {
        for (const auto& branch:branches) {
            auto to=destination(branch);
            if (to!=missing) flow.edge(branch.source,to,branch.pos);
        }
        flow.emit(out);
    }
};

class Scanner {
    const File& file;
    Program program;
    Output out;
    Lines positions;
    String local;
    Procedure procedure;

    // Start a fresh scope at each entry or explicit section/procedure boundary.
    void close() {
        procedure.finish(out);
        procedure=Procedure{};
    }

    // Preserve the export and file-private namespaces used by the resolver.
    void label(View name,Pos pos) {
        if (program.object(name)) {
            close();
        } else if (program.entry(name,procedure.owner!=missing,procedure.locked)) {
            close();
            auto id=out.node(pos,name,"function");
            out.define(id,local+String(name));
            if (program.globals.contains(name)) out.define(id,"asm:export:"+String(name));
            procedure.function=name;
            procedure.owner=id;
            procedure.locked=program.functions.contains(name);
            procedure.label(id,name);
        } else if (procedure.owner!=missing) {
            auto signature=String(procedure.function)+"::"+String(name);
            auto id=out.node(pos,name,"label",signature);
            out.local_link(procedure.owner,id,pos,"contains");
            procedure.label(id,name);
        }
    }

public:
    explicit Scanner(const File& input):file(input),program(file),out(file,"native-assembly"),
        positions(file.text),local("asm:file:"+file.path+":") {}

    // A local definition shadows same-named exports before and after the call.
    Facts run() {
        for (auto site:program.sites) {
            auto name=site.target;
            Pos pos{};
            if (!name.empty()) pos=program.position(positions,file.text,name);
            if (site.action==Action::end) close();
            else if (site.action==Action::label) label(name,pos);
            else if (procedure.owner==missing) continue;
            else if (site.action==Action::begin) procedure.locked=true;
            else if (site.action==Action::call) {
                auto key=(program.defined.contains(name)?local:"asm:export:")+String(name);
                out.use(procedure.owner,pos,name,key);
            } else procedure.transfer(site,pos);
        }
        procedure.finish(out);
        return out.finish();
    }
};
}

namespace ct {
// Publish nothing from malformed or over-budget input.
Facts scan_assembly(const File& file) {
    try { return assembly::Scanner(file).run(); }
    catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
