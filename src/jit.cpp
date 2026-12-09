#include "ddb/jit.hpp"

#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>

#include <map>
#include <mutex>
#include <stdexcept>

namespace ddb {
namespace {

template <typename T>
T check(llvm::Expected<T> v) {
    if (!v) throw std::runtime_error("llvm: " + llvm::toString(v.takeError()));
    return std::move(*v);
}

void optimize_module(llvm::Module& m) {
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cam;
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cam, mam);
    pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2).run(m, mam);
}

llvm::CmpInst::Predicate to_llvm(Op op) {
    switch (op) {
        case Op::Eq: return llvm::CmpInst::ICMP_EQ;
        case Op::Ne: return llvm::CmpInst::ICMP_NE;
        case Op::Lt: return llvm::CmpInst::ICMP_SLT;
        case Op::Le: return llvm::CmpInst::ICMP_SLE;
        case Op::Gt: return llvm::CmpInst::ICMP_SGT;
        case Op::Ge: return llvm::CmpInst::ICMP_SGE;
    }
    return llvm::CmpInst::ICMP_EQ;
}

// Emits a branch-free loop:  out[n] = row; n += all_predicates(row);
std::unique_ptr<llvm::Module> build(llvm::LLVMContext& ctx, const std::string& name, const std::vector<BoundPredicate>& preds) {
    auto mod = std::make_unique<llvm::Module>(name, ctx);
    llvm::IRBuilder<> b(ctx);
    auto* i64 = b.getInt64Ty();
    auto* i32 = b.getInt32Ty();
    auto* ptr = llvm::PointerType::getUnqual(ctx);
    auto* fty = llvm::FunctionType::get(i64, {ptr, i64, i64, ptr}, false);
    auto* fn = llvm::Function::Create(fty, llvm::Function::ExternalLinkage, name, mod.get());
    auto* cols = fn->getArg(0);
    auto* begin = fn->getArg(1);
    auto* end = fn->getArg(2);
    auto* out = fn->getArg(3);

    auto* entry = llvm::BasicBlock::Create(ctx, "entry", fn);
    auto* loop = llvm::BasicBlock::Create(ctx, "loop", fn);
    auto* exit = llvm::BasicBlock::Create(ctx, "exit", fn);

    b.SetInsertPoint(entry);
    std::vector<llvm::Value*> bases;
    for (size_t i = 0; i < preds.size(); ++i)
        bases.push_back(b.CreateLoad(ptr, b.CreateConstGEP1_64(ptr, cols, i)));
    b.CreateCondBr(b.CreateICmpSLT(begin, end), loop, exit);

    b.SetInsertPoint(loop);
    auto* row = b.CreatePHI(i64, 2);
    auto* count = b.CreatePHI(i64, 2);
    llvm::Value* pass = b.getTrue();
    for (size_t i = 0; i < preds.size(); ++i) {
        auto* v = b.CreateLoad(i64, b.CreateGEP(i64, bases[i], row));
        pass = b.CreateAnd(pass, b.CreateICmp(to_llvm(preds[i].op), v, b.getInt64(preds[i].value)));
    }
    b.CreateStore(b.CreateTrunc(row, i32), b.CreateGEP(i32, out, count));
    auto* next_count = b.CreateAdd(count, b.CreateZExt(pass, i64));
    auto* next_row = b.CreateAdd(row, b.getInt64(1));
    row->addIncoming(begin, entry);
    row->addIncoming(next_row, loop);
    count->addIncoming(b.getInt64(0), entry);
    count->addIncoming(next_count, loop);
    b.CreateCondBr(b.CreateICmpSLT(next_row, end), loop, exit);

    b.SetInsertPoint(exit);
    auto* result = b.CreatePHI(i64, 2);
    result->addIncoming(b.getInt64(0), entry);
    result->addIncoming(next_count, loop);
    b.CreateRet(result);

    if (llvm::verifyFunction(*fn)) throw std::runtime_error("llvm: generated invalid IR");
    return mod;
}

}  // namespace

struct Jit::Impl {
    std::unique_ptr<llvm::orc::LLJIT> jit;
    std::map<std::string, FilterFn> cache;
    std::mutex mu;
    uint64_t next_id = 0;
};

Jit::Jit() : impl_(std::make_unique<Impl>()) {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
    });
    impl_->jit = check(llvm::orc::LLJITBuilder().create());
}
Jit::~Jit() = default;

FilterFn Jit::compile(const std::vector<BoundPredicate>& preds) {
    std::string key;
    for (const auto& p : preds) key += std::to_string(static_cast<int>(p.op)) + ":" + std::to_string(p.value) + ";";
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (auto it = impl_->cache.find(key); it != impl_->cache.end()) return it->second;

    const std::string name = "filter_" + std::to_string(impl_->next_id++);
    auto ctx = std::make_unique<llvm::LLVMContext>();
    auto mod = build(*ctx, name, preds);
    mod->setDataLayout(impl_->jit->getDataLayout());
    optimize_module(*mod);
    if (auto err = impl_->jit->addIRModule(llvm::orc::ThreadSafeModule(std::move(mod), std::move(ctx))))
        throw std::runtime_error("llvm: " + llvm::toString(std::move(err)));
    auto fn = check(impl_->jit->lookup(name)).toPtr<FilterFn>();
    impl_->cache.emplace(key, fn);
    return fn;
}

size_t Jit::cached() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->cache.size();
}

}  // namespace ddb
