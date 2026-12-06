// SPDX-License-Identifier: MIT
//
// 案 A (internal/design/x1-plan.md の「案 A: ポインタと整数の境目で変換する」): XNU のカーネルの番地を、ポインタは窓の形
// (0x0E8000000000〜0x100000000000。ホストで本当に置いた番地)、整数は本物の形 (0xFFFFFE8000000000〜。上位 20 ビットが 1)
// にする LLVM のパス。整数の側が本物の XNU と同じになるので、上位ビットを読む・作るコード (符号の拡張、印のビット、
// 範囲の比べ) が直さずにそのまま動く。
//
// 変換 (どちらも窓の範囲の値だけを動かす。ユーザーの番地、ホストの番地、NULL は動かさない):
//   ポインタ → 整数 (ptrtoint): p が [WIN_LO, WIN_HI) なら p + DELTA
//   整数 → ポインタ (inttoptr): i が REAL_LO 以上なら i - DELTA
//
// 2 段で掛ける:
// 1. 最適化の前 (PipelineStart): ソースのキャストを、中の見えない関数 __ydk_p2i / __ydk_i2p の呼び出しに置き換える。
//    最適化がキャストを消したり (inttoptr(ptrtoint p) → p は変換しても同じなので構わない)、整数の store をポインタの
//    store に直したり (それだと窓の形がメモリに入る) できないようにする。定数式 (大域の初期値を含む) はここで直す:
//    大域の番地の ptrtoint は「+ DELTA」の定数式に、本物の形の整数の inttoptr は窓の形の定数にする
// 2. 最適化の後 (OptimizerLast): 呼び出しを変換の命令に展開する。最適化が作ったキャスト (ループの変形などが作る
//    ptrtoint / inttoptr) も同じく変換する (すべての整数が本物の形、で揃える)
//
// 見張り (-mllvm -ydkwin-check か、環境変数 YDKWIN_CHECK=1): 展開する所で、本物の形のポインタ (整数の番地がキャストを通らずにポインタになった) と、
// 窓の形の整数 (ポインタがキャストを通らずに整数になった。.s やホストが作った値も) を見つけたら
// ydk_win_leak(値, 種類, 場所) を呼ぶ (arch 層。場所ごとに 1 回出す)。
//
// 64 ビットの整数とアドレス空間 0 のポインタだけを扱う (32 ビット以下への ptrtoint は、下の 44 ビットが両方の形で
// 同じなので変えない)。
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugProgramInstruction.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace llvm;

static cl::opt<bool> Check("ydkwin-check", cl::init(false), cl::desc("yadokari: report window/real form leaks"));
// 見張りは環境変数 YDKWIN_CHECK=1 でも入る (アセンブラーの呼び出しは -fplugin を読まないので、-mllvm を XNU の
// すべてのコンパイルの引数に置けない)
static bool checkOn() { const char *e = getenv("YDKWIN_CHECK"); return Check || (e && e[0] == '1'); }
static cl::opt<bool> Stats("ydkwin-stats", cl::init(false), cl::desc("yadokari: print per-module counts"));
static cl::opt<bool> Disable("ydkwin-disable", cl::init(false), cl::desc("yadokari: do not convert"));

static const uint64_t WIN_LO = 0x0E8000000000ULL;
static const uint64_t WIN_HI = 0x100000000000ULL;
static const uint64_t DELTA = 0xFFFFF00000000000ULL;
static const uint64_t REAL_LO = WIN_LO + DELTA; // 0xFFFFFE8000000000

static const char *P2I = "__ydk_p2i";
static const char *I2P = "__ydk_i2p";

namespace {

struct Counts {
	unsigned p2i = 0, i2p = 0, ce_p2i = 0, ce_i2p = 0, late_p2i = 0, late_i2p = 0, skipped = 0, pun_mem = 0,
		 pun_call = 0, atomic_raw = 0, win_cmp = 0;
};

bool isPtr0(Type *T) { return T->isPointerTy() && T->getPointerAddressSpace() == 0; }
bool isI64(Type *T) { return T->isIntegerTy(64); }

// 定数のポインタの元が大域 (関数を含む) か。null を元にする offsetof の形などは違う
bool globalBased(const Constant *C)
{
	const Value *V = C;
	for (;;) {
		if (auto *GEP = dyn_cast<GEPOperator>(V)) {
			V = GEP->getPointerOperand();
			continue;
		}
		if (auto *O = dyn_cast<Operator>(V)) {
			if (O->getOpcode() == Instruction::BitCast || O->getOpcode() == Instruction::AddrSpaceCast) {
				V = O->getOperand(0);
				continue;
			}
		}
		break;
	}
	return isa<GlobalValue>(V);
}

// 定数式の中の大域を指す ptrtoint を「+ DELTA」に、整数の inttoptr を窓の形にする (1 段目だけで使う)
struct ConstFixer {
	Counts &N;
	std::map<Constant *, Constant *> memo;
	explicit ConstFixer(Counts &n) : N(n) {}

	bool needs(Constant *C, unsigned depth = 0)
	{
		if (isa<GlobalValue>(C) || depth > 64)
			return false;
		if (auto *CE = dyn_cast<ConstantExpr>(C)) {
			if (CE->getOpcode() == Instruction::PtrToInt && isI64(CE->getType()) &&
			    isPtr0(CE->getOperand(0)->getType()))
				return true;
			if (CE->getOpcode() == Instruction::IntToPtr && isPtr0(CE->getType()) &&
			    isI64(CE->getOperand(0)->getType()))
				return true;
		}
		if (isa<ConstantExpr>(C) || isa<ConstantAggregate>(C)) {
			for (Use &U : C->operands())
				if (auto *OC = dyn_cast<Constant>(U.get()))
					if (needs(OC, depth + 1))
						return true;
		}
		return false;
	}

	Constant *fix(Constant *C)
	{
		if (!needs(C))
			return C;
		auto it = memo.find(C);
		if (it != memo.end())
			return it->second;
		Constant *R = C;
		Type *I64 = Type::getInt64Ty(C->getContext());
		if (auto *CE = dyn_cast<ConstantExpr>(C)) {
			if (CE->getOpcode() == Instruction::PtrToInt && isI64(CE->getType()) &&
			    isPtr0(CE->getOperand(0)->getType())) {
				Constant *Op = fix(CE->getOperand(0));
				R = ConstantExpr::getPtrToInt(Op, I64);
				if (globalBased(Op)) {
					R = ConstantExpr::getAdd(R, ConstantInt::get(I64, DELTA));
					N.ce_p2i++;
				} else if (auto *OE = dyn_cast<ConstantExpr>(Op);
					   OE && OE->getOpcode() == Instruction::IntToPtr && isa<ConstantInt>(OE->getOperand(0))) {
					// 整数から作った定数のポインタ (上で窓の形にしたもの。IP_DEAD = (ipc_port_t)~0 など) を整数に戻す:
					// 実行時の ptrtoint と同じく、窓の中なら本物の形にする。しないと「p != IP_DEAD」を整数で比べる所
					// (clang が畳んだもの) で、実行時の値 (本物の形 ~0) と定数 (窓の形 0xfffffffffff) が合わず、死んだ
					// ポートを有効と見た (ipc_kmsg_copyout_header の ip_release(reply))
					uint64_t w = cast<ConstantInt>(OE->getOperand(0))->getZExtValue();
					if (w >= WIN_LO && w < WIN_HI) {
						R = ConstantInt::get(I64, w + DELTA);
						N.ce_p2i++;
					}
				}
			} else if (CE->getOpcode() == Instruction::IntToPtr && isPtr0(CE->getType()) &&
				   isI64(CE->getOperand(0)->getType())) {
				Constant *X = fix(CE->getOperand(0));
				if (auto *CI = dyn_cast<ConstantInt>(X)) {
					uint64_t v = CI->getZExtValue();
					if (v >= REAL_LO) {
						v -= DELTA;
						N.ce_i2p++;
					}
					R = ConstantExpr::getIntToPtr(ConstantInt::get(I64, v), CE->getType());
				} else {
					// 大域の番地から作った整数 (上で本物の形になっている) と見なして窓に戻す
					R = ConstantExpr::getIntToPtr(ConstantExpr::getAdd(X, ConstantInt::get(I64, 0 - DELTA)),
								      CE->getType());
					N.ce_i2p++;
				}
			} else {
				SmallVector<Constant *, 8> Ops;
				for (Use &U : CE->operands())
					Ops.push_back(fix(cast<Constant>(U.get())));
				R = CE->getWithOperands(Ops);
			}
		} else if (auto *CA = dyn_cast<ConstantAggregate>(C)) {
			SmallVector<Constant *, 8> Ops;
			for (Use &U : CA->operands())
				Ops.push_back(fix(cast<Constant>(U.get())));
			if (auto *ST = dyn_cast<StructType>(CA->getType()))
				R = ConstantStruct::get(ST, Ops);
			else if (auto *AT = dyn_cast<ArrayType>(CA->getType()))
				R = ConstantArray::get(AT, Ops);
			else
				R = ConstantVector::get(Ops);
		}
		memo[C] = R;
		return R;
	}
};


// ---- pun (キャストを通らずにポインタと整数が入れ替わる所) ----
//
// 型の分かるメモリ (ローカル変数 alloca、大域変数、構造体や配列の欄の GEP。共用体は先頭の欄の型) について:
// - 欄の型と違う型 (ポインタの欄を i64 で、i64 の欄をポインタで) で読み書きする所に、キャストと同じ変換を入れる
// - 欄 (ローカル変数か大域変数の中) の番地を関数に渡したら、戻った後で欄の値をその型の形にそろえる
//   (例: kmem_alloc(map, (vm_offset_t *)&ptr, ...) は整数 (本物の形) をポインタの変数に書く)。ポインタの欄は
//   いつもそろえる (本物の形の値を持つポインタは無い)。i64 の欄は、デバッグ情報の型が番地の型 (vm_offset_t など)
//   のときだけそろえる (時刻などがたまたま窓の範囲に入ることがあるため)
// どちらの向きでも、もう正しい形の値は変わらない。

Type *slotType(Value *P)
{
	Type *T = nullptr;
	if (auto *G = dyn_cast<GEPOperator>(P))
		T = G->getResultElementType();
	else if (auto *A = dyn_cast<AllocaInst>(P))
		T = A->getAllocatedType();
	else if (auto *GV = dyn_cast<GlobalVariable>(P))
		T = GV->getValueType();
	for (int d = 0; T && d < 16; d++) {
		if (T->isStructTy() && T->getStructNumElements() > 0)
			T = T->getStructElementType(0);
		else if (T->isArrayTy())
			T = T->getArrayElementType();
		else
			break;
	}
	return T;
}

bool isAddrDIType(const DIType *T)
{
	static const char *names[] = {"vm_offset_t", "vm_address_t", "vm_map_offset_t", "vm_map_address_t",
				      "mach_vm_address_t", "mach_vm_offset_t", "uintptr_t", "intptr_t", "pointer_t",
				      "vm_map_addr_t", nullptr};
	for (int depth = 0; T && depth < 16; depth++) {
		auto *D = dyn_cast<DIDerivedType>(T);
		if (!D)
			return false;
		unsigned tag = D->getTag();
		if (tag == dwarf::DW_TAG_typedef) {
			for (int i = 0; names[i]; i++)
				if (D->getName() == names[i])
					return true;
		} else if (tag != dwarf::DW_TAG_const_type && tag != dwarf::DW_TAG_volatile_type &&
			   tag != dwarf::DW_TAG_atomic_type) {
			return false;
		}
		T = D->getBaseType();
	}
	return false;
}


// 呼び出しの引数の欄の型 (構造体の先頭の欄へは下りない: 構造体の番地を渡すのは、先頭の欄の番地を渡すことではない)
Type *slotTypeExact(Value *P)
{
	if (auto *G = dyn_cast<GEPOperator>(P))
		return G->getResultElementType();
	if (auto *A = dyn_cast<AllocaInst>(P))
		return A->getAllocatedType();
	if (auto *GV = dyn_cast<GlobalVariable>(P))
		return GV->getValueType();
	return nullptr;
}

// 最適化の前の IR では、引数が一時の変数を通る (store %gep → %tmp、load %tmp → 引数)。一時の変数への store が
// 1 つだけなら、その値までさかのぼる (欄の型を知るためだけに使う)
Value *resolveSlot(Value *V)
{
	for (int d = 0; d < 8; d++) {
		auto *L = dyn_cast<LoadInst>(V);
		if (!L || !L->isSimple())
			return V;
		auto *AI = dyn_cast<AllocaInst>(L->getPointerOperand());
		if (!AI)
			return V;
		StoreInst *Only = nullptr;
		for (User *U : AI->users()) {
			if (auto *S = dyn_cast<StoreInst>(U)) {
				if (S->getPointerOperand() != AI || Only)
					return V;
				Only = S;
			} else if (!isa<LoadInst>(U) && !isa<IntrinsicInst>(U)) {
				return V;
			}
		}
		if (!Only)
			return V;
		V = Only->getValueOperand();
	}
	return V;
}


bool feedsAtomicOnly(Value *V);
bool fromAtomic(Value *V);

// アトミックな操作の番地 (os_cast_to_atomic_pointer の inttoptr(ptrtoint(x)) の往復と、一時の変数をはがす)
Value *atomicAddr(Value *A)
{
	for (int d = 0; d < 8; d++) {
		A = resolveSlot(A);
		if (auto *I2P = dyn_cast<IntToPtrInst>(A))
			if (auto *P2I = dyn_cast<PtrToIntInst>(I2P->getOperand(0))) {
				A = P2I->getOperand(0);
				continue;
			}
		break;
	}
	return A;
}

Value *atomicPtrOperand(User *U)
{
	if (auto *S = dyn_cast<StoreInst>(U))
		return S->getPointerOperand();
	if (auto *L = dyn_cast<LoadInst>(U))
		return L->getPointerOperand();
	if (auto *X = dyn_cast<AtomicCmpXchgInst>(U))
		return X->getPointerOperand();
	if (auto *R = dyn_cast<AtomicRMWInst>(U))
		return R->getPointerOperand();
	return nullptr;
}

// ポインタの欄に対するアトミックな操作のための ptrtoint / inttoptr (clang がポインタを i64 で運ぶ) か。
// その欄の型がポインタなら、ビットの写しなので変換しない (整数の欄に (uintptr_t)p を書くのは本当のキャスト)
bool atomicBitcastP2I(PtrToIntInst *P)
{
	if (!feedsAtomicOnly(P))
		return false;
	for (User *U : P->users()) {
		Value *A = atomicPtrOperand(U);
		Type *T = A ? slotTypeExact(atomicAddr(A)) : nullptr;
		if (!T || !T->isPointerTy())
			return false;
	}
	return true;
}

bool atomicBitcastI2P(IntToPtrInst *Q)
{
	Value *V = Q->getOperand(0);
	if (!fromAtomic(V))
		return false;
	User *Op = isa<ExtractValueInst>(V) ? cast<User>(cast<ExtractValueInst>(V)->getAggregateOperand()) : cast<User>(V);
	Value *A = atomicPtrOperand(Op);
	Type *T = A ? slotTypeExact(atomicAddr(A)) : nullptr;
	return T && T->isPointerTy();
}

// 呼び出しの後でそろえてよい欄か (元がローカル変数か大域変数。ヒープの欄は、呼ばれた側が解放しうるので触らない)
bool ownedSlot(Value *P)
{
	const Value *U = getUnderlyingObject(P);
	return isa<AllocaInst>(U) || isa<GlobalVariable>(U);
}


// clang はポインタのアトミックな操作を i64 で行う (ポインタを一時の変数に置き、i64 で読んで cmpxchg / atomicrmw /
// store atomic に渡し、結果の i64 を一時の変数に書いてポインタで読む)。これはビットの写しで、キャストではないので
// pun として変えない
bool feedsAtomicOnly(Value *V)
{
	if (V->use_empty())
		return false;
	for (Use &U : V->uses()) {
		User *Us = U.getUser();
		if (auto *S = dyn_cast<StoreInst>(Us)) {
			if (S->isAtomic() && U.getOperandNo() == 0)
				continue;
		} else if (isa<AtomicCmpXchgInst>(Us)) {
			if (U.getOperandNo() == 1 || U.getOperandNo() == 2)
				continue;
		} else if (isa<AtomicRMWInst>(Us)) {
			if (U.getOperandNo() == 1)
				continue;
		}
		return false;
	}
	return true;
}

bool fromAtomic(Value *V)
{
	if (auto *L = dyn_cast<LoadInst>(V))
		return L->isAtomic();
	if (auto *E = dyn_cast<ExtractValueInst>(V))
		return isa<AtomicCmpXchgInst>(E->getAggregateOperand());
	return isa<AtomicRMWInst>(V);
}

std::string siteNameOf(Instruction *I)
{
	std::string s;
	raw_string_ostream o(s);
	if (const DebugLoc &DL = I->getDebugLoc()) {
		o << DL->getFilename() << ":" << DL->getLine();
	} else {
		o << "?";
	}
	o << " " << I->getFunction()->getName();
	return o.str();
}

FunctionCallee declP2I(Module &M)
{
	LLVMContext &Ctx = M.getContext();
	FunctionType *FT = FunctionType::get(Type::getInt64Ty(Ctx), {PointerType::get(Ctx, 0)}, false);
	FunctionCallee F = M.getOrInsertFunction(P2I, FT);
	if (auto *Fn = dyn_cast<Function>(F.getCallee())) {
		Fn->setDoesNotAccessMemory();
		Fn->setDoesNotThrow();
		Fn->setWillReturn();
		Fn->addFnAttr(Attribute::Speculatable);
		Fn->addFnAttr(Attribute::NoCallback);
	}
	return F;
}

static const char *RAWP2I = "__ydk_raw_p2i";
static const char *RAWI2P = "__ydk_raw_i2p";

// 変換しないキャスト (アトミックな操作のビットの写し)。最後の段でただの ptrtoint / inttoptr に戻す
FunctionCallee declRaw(Module &M, bool p2i)
{
	LLVMContext &Ctx = M.getContext();
	Type *I64 = Type::getInt64Ty(Ctx), *Ptr = PointerType::get(Ctx, 0);
	FunctionType *FT = p2i ? FunctionType::get(I64, {Ptr}, false) : FunctionType::get(Ptr, {I64}, false);
	FunctionCallee F = M.getOrInsertFunction(p2i ? RAWP2I : RAWI2P, FT);
	if (auto *Fn = dyn_cast<Function>(F.getCallee())) {
		Fn->setDoesNotAccessMemory();
		Fn->setDoesNotThrow();
		Fn->setWillReturn();
		Fn->addFnAttr(Attribute::Speculatable);
		Fn->addFnAttr(Attribute::NoCallback);
	}
	return F;
}

FunctionCallee declI2P(Module &M)
{
	LLVMContext &Ctx = M.getContext();
	FunctionType *FT = FunctionType::get(PointerType::get(Ctx, 0), {Type::getInt64Ty(Ctx)}, false);
	FunctionCallee F = M.getOrInsertFunction(I2P, FT);
	if (auto *Fn = dyn_cast<Function>(F.getCallee())) {
		Fn->setDoesNotAccessMemory();
		Fn->setDoesNotThrow();
		Fn->setWillReturn();
		Fn->addFnAttr(Attribute::Speculatable);
		Fn->addFnAttr(Attribute::NoCallback);
	}
	return F;
}

void printStats(Module &M, const char *stage, const Counts &N)
{
	if (!Stats)
		return;
	errs() << "ydkwin " << stage << " " << M.getSourceFileName() << ": p2i " << N.p2i << " i2p " << N.i2p << " ce_p2i "
	       << N.ce_p2i << " ce_i2p " << N.ce_i2p << " late_p2i " << N.late_p2i << " late_i2p " << N.late_i2p
	       << " skipped " << N.skipped << " pun_mem " << N.pun_mem << " pun_call " << N.pun_call << " atomic_raw " << N.atomic_raw << "\n";
}

// 1 段目: キャストを呼び出しに、定数式を直す
struct WinStart : PassInfoMixin<WinStart> {
	// ローカル変数 → デバッグ情報の変数 (番地の型の i64 の欄を見分ける)
	std::map<Value *, const DILocalVariable *> declared(Function &F)
	{
		std::map<Value *, const DILocalVariable *> m;
		for (Instruction &I : instructions(F))
			for (DbgVariableRecord &DVR : filterDbgVars(I.getDbgRecordRange()))
				if (DVR.isDbgDeclare() && DVR.getVariable())
					m[DVR.getVariableLocationOp(0)] = DVR.getVariable();
		return m;
	}

	bool addrIntSlot(Value *P, const std::map<Value *, const DILocalVariable *> &decl)
	{
		const Value *U = getUnderlyingObject(P);
		if (U != P)
			return false; // 欄の途中は型が分からない
		auto it = decl.find(const_cast<Value *>(U));
		if (it != decl.end())
			return isAddrDIType(it->second->getType());
		if (auto *GV = dyn_cast<GlobalVariable>(U)) {
			SmallVector<DIGlobalVariableExpression *, 1> GVEs;
			const_cast<GlobalVariable *>(GV)->getDebugInfo(GVEs);
			for (auto *E : GVEs)
				if (E->getVariable() && isAddrDIType(E->getVariable()->getType()))
					return true;
		}
		return false;
	}

	void report(Module &M, IRBuilder<> &B, Instruction *At, Value *V, unsigned kind)
	{
		if (!checkOn())
			return;
		LLVMContext &Ctx = M.getContext();
		std::string n = siteNameOf(At);
		Constant *S = ConstantDataArray::getString(Ctx, n);
		auto *G = new GlobalVariable(M, S->getType(), true, GlobalValue::PrivateLinkage, S, ".ydkwin.site");
		G->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
		FunctionCallee L = M.getOrInsertFunction(
		    "ydk_win_leak", FunctionType::get(Type::getVoidTy(Ctx),
						      {Type::getInt64Ty(Ctx), Type::getInt32Ty(Ctx), PointerType::get(Ctx, 0)}, false));
		B.CreateCall(L, {V, ConstantInt::get(Type::getInt32Ty(Ctx), kind), G});
	}

	void fixPuns(Module &M, Function &F, FunctionCallee FP, FunctionCallee FI, Counts &N)
	{
		auto decl = declared(F);
		std::vector<Instruction *> mem;
		std::vector<std::pair<CallBase *, std::pair<Value *, bool>>> calls; // (呼び出し, (欄, ポインタの欄か))
		for (Instruction &I : instructions(F)) {
			if (auto *L = dyn_cast<LoadInst>(&I)) {
				Type *T = slotType(L->getPointerOperand());
				if (L->isSimple() && T && ((T->isPointerTy() && isI64(L->getType())) ||
							   (isI64(T) && isPtr0(L->getType()))))
					mem.push_back(L);
			} else if (auto *St = dyn_cast<StoreInst>(&I)) {
				Type *T = slotType(St->getPointerOperand());
				Type *VT = St->getValueOperand()->getType();
				if (St->isSimple() && T && ((T->isPointerTy() && isI64(VT)) || (isI64(T) && isPtr0(VT))))
					mem.push_back(St);
			} else if (auto *C = dyn_cast<CallBase>(&I)) {
				if (isa<InvokeInst>(C) || isa<CallBrInst>(C))
					continue;
				Function *Callee = C->getCalledFunction();
				if (Callee && Callee->getName().starts_with("__ydk_"))
					continue;
				unsigned nargs = C->arg_size();
				if (Callee && Callee->isIntrinsic()) {
					Intrinsic::ID id = Callee->getIntrinsicID();
					if (id != Intrinsic::memcpy && id != Intrinsic::memmove && id != Intrinsic::memset)
						continue;
					nargs = 1; // 書き込む先だけ
				}
				for (unsigned a = 0; a < nargs; a++) {
					Value *A = C->getArgOperand(a);
					if (!isPtr0(A->getType()) || C->paramHasAttr(a, Attribute::ByVal))
						continue;
					Value *R = resolveSlot(A);
					Type *T = slotTypeExact(R);
					// ポインタの欄は構造体の欄 (ヒープ) も見る (kmem_alloc(..., (vm_offset_t *)&s->buf) の形)
					if (T && T->isPointerTy() && (ownedSlot(R) || isa<GEPOperator>(R)))
						calls.push_back({C, {A, true}});
					else if (T && isI64(T) && ownedSlot(R) && addrIntSlot(R, decl))
						calls.push_back({C, {A, false}});
				}
			}
		}
		Type *I64 = Type::getInt64Ty(M.getContext());
		Type *Ptr = PointerType::get(M.getContext(), 0);
		// clang がポインタのアトミックな操作のために作る一時の変数の形 (ポインタを置いて i64 で読み、アトミックな
		// 操作に渡す / アトミックな操作の結果の i64 を置いてポインタで読む) はビットの写し。最適化がこれを
		// ptrtoint / inttoptr に直すと最後の段で変換されてしまうので、変換しないキャストの呼び出しにしておく
		FunctionCallee RP = declRaw(M, true), RI = declRaw(M, false);
		for (Instruction *I : mem) {
			IRBuilder<> B(I);
			if (auto *L = dyn_cast<LoadInst>(I)) {
				Value *R;
				bool atomicCopy = isI64(L->getType()) && feedsAtomicOnly(L);
				if (isI64(L->getType())) {
					LoadInst *NL = B.CreateAlignedLoad(Ptr, L->getPointerOperand(), L->getAlign());
					R = B.CreateCall(atomicCopy ? RP : FP, {NL});
				} else {
					LoadInst *NL = B.CreateAlignedLoad(I64, L->getPointerOperand(), L->getAlign());
					R = B.CreateCall(FI, {NL});
				}
				cast<Instruction>(R)->setDebugLoc(L->getDebugLoc());
				L->replaceAllUsesWith(R);
				L->eraseFromParent();
			} else {
				auto *St = cast<StoreInst>(I);
				Value *V = St->getValueOperand();
				Value *NV = isI64(V->getType()) ? (Value *)B.CreateCall(fromAtomic(V) ? RI : FI, {V})
								: (Value *)B.CreateCall(FP, {V});
				B.CreateAlignedStore(NV, St->getPointerOperand(), St->getAlign());
				St->eraseFromParent();
			}
			N.pun_mem++;
		}
		for (auto &e : calls) {
			CallBase *C = e.first;
			Value *A = e.second.first;
			bool isPtrSlot = e.second.second;
			Instruction *Next = C->getNextNode();
			if (!Next)
				continue;
			// 欄の番地が NULL の近く (NULL のポインタの構造体の欄。kern_exec.c の mac_vnode_label_alloc(NULL) が
			// &vp->v_label を渡す。呼ばれた側はその番地を覚えるだけで、そこを読まない) なら見ない
			IRBuilder<> B0(Next);
			Value *Valid = B0.CreateICmpUGE(A, ConstantExpr::getIntToPtr(ConstantInt::get(I64, 0x10000), Ptr));
			Instruction *VT = SplitBlockAndInsertIfThen(Valid, Next->getIterator(), false);
			IRBuilder<> B(VT);
			// 判定は欄の生のビットを i64 で読む (ポインタで読むと、呼ばれた側の i64 の store を最適化が inttoptr で
			// 受け渡し、その inttoptr が変換されて「もう窓の形」に見えてしまう)。書き戻しはポインタの欄なら
			// ポインタの型で (i64 で書くと、後のポインタの読み出しへの受け渡しが inttoptr になり、見張りが報告する)
			// volatile: この読み出しを、後のポインタの読み出しに (inttoptr で) 使い回させない
			LoadInst *Raw = B.CreateLoad(I64, A, /*isVolatile=*/true, "ydkwin.slot");
			// 印: 最適化がこの値を後のポインタの読み出しに inttoptr で使い回したとき、見張りの対象にしない
			Raw->setMetadata("ydkwin.norm", MDNode::get(M.getContext(), {}));
			Value *Cond;
			if (isPtrSlot)
				Cond = B.CreateICmpUGE(Raw, ConstantInt::get(I64, REAL_LO));
			else
				Cond = B.CreateICmpULT(B.CreateSub(Raw, ConstantInt::get(I64, WIN_LO)),
						       ConstantInt::get(I64, WIN_HI - WIN_LO));
			MDBuilder MDB(M.getContext());
			Instruction *Then = SplitBlockAndInsertIfThen(Cond, VT->getIterator(), false,
								     MDB.createUnlikelyBranchWeights());
			IRBuilder<> TB(Then);
			if (isPtrSlot)
				TB.CreateStore(TB.CreateCall(RI, {TB.CreateSub(Raw, ConstantInt::get(I64, DELTA))}), A);
			else
				TB.CreateStore(TB.CreateAdd(Raw, ConstantInt::get(I64, DELTA)), A);
			report(M, TB, C, Raw, isPtrSlot ? 3 : 4);
			N.pun_call++;
		}
	}

	PreservedAnalyses run(Module &M, ModuleAnalysisManager &)
	{
		if (Disable)
			return PreservedAnalyses::all();
		Counts N;
		ConstFixer CF(N);
		// 大域の初期値
		for (GlobalVariable &G : M.globals())
			if (G.hasInitializer()) {
				Constant *I = G.getInitializer();
				Constant *NI = CF.fix(I);
				if (NI != I)
					G.setInitializer(NI);
			}
		FunctionCallee FP = declP2I(M), FI = declI2P(M);
		for (Function &F : M) {
			if (F.isDeclaration())
				continue;
			fixPuns(M, F, FP, FI, N);
			std::vector<Instruction *> work;
			for (Instruction &I : instructions(F)) {
				// 命令の定数の引数
				for (unsigned k = 0; k < I.getNumOperands(); k++) {
					auto *C = dyn_cast<Constant>(I.getOperand(k));
					if (!C || isa<GlobalValue>(C) || isa<BasicBlock>(I.getOperand(k)))
						continue;
					if (isa<PHINode>(I) || !isa<ConstantData>(C)) {
						Constant *NC = CF.fix(C);
						if (NC != C)
							I.setOperand(k, NC);
					}
				}
				if (isa<PtrToIntInst>(I) || isa<IntToPtrInst>(I))
					work.push_back(&I);
			}
			// アトミックな操作のビットの写しは、置き換える前に (番地のキャストの往復が残っているうちに) 決める
			std::set<Instruction *> raw;
			for (Instruction *I : work) {
				if (auto *P = dyn_cast<PtrToIntInst>(I)) {
					if (isI64(P->getType()) && isPtr0(P->getOperand(0)->getType()) && atomicBitcastP2I(P))
						raw.insert(I);
				} else if (auto *Q = dyn_cast<IntToPtrInst>(I)) {
					if (isPtr0(Q->getType()) && isI64(Q->getOperand(0)->getType()) && atomicBitcastI2P(Q))
						raw.insert(I);
				}
			}
			FunctionCallee RP = declRaw(M, true), RI = declRaw(M, false);
			for (Instruction *I : work) {
				IRBuilder<> B(I);
				Value *R = nullptr;
				if (raw.count(I)) {
					// 最後の段で、変換しないただのキャストに戻す
					R = isa<PtrToIntInst>(I) ? B.CreateCall(RP, {I->getOperand(0)}) : B.CreateCall(RI, {I->getOperand(0)});
					N.atomic_raw++;
				} else if (auto *P = dyn_cast<PtrToIntInst>(I)) {
					if (isI64(P->getType()) && isPtr0(P->getOperand(0)->getType())) {
						R = B.CreateCall(FP, {P->getOperand(0)});
						N.p2i++;
					} else if (P->getType()->isVectorTy()) {
						N.skipped++;
					}
				} else if (auto *Q = dyn_cast<IntToPtrInst>(I)) {
					if (isPtr0(Q->getType()) && isI64(Q->getOperand(0)->getType())) {
						R = B.CreateCall(FI, {Q->getOperand(0)});
						N.i2p++;
					} else if (Q->getType()->isVectorTy()) {
						N.skipped++;
					}
				}
				if (R) {
					cast<Instruction>(R)->setDebugLoc(I->getDebugLoc());
					I->replaceAllUsesWith(R);
					I->eraseFromParent();
				}
			}
		}
		printStats(M, "start", N);
		return PreservedAnalyses::none();
	}
};

std::string siteName(Instruction *I) { return siteNameOf(I); }

// 2 段目: 実行時の ptrtoint (本物の形にする) の値と、等しいかで比べる相手の定数 (icmp eq/ne、switch の case) や、
// 同じ値の流れに合流する定数 (phi、select) が窓の範囲なら本物の形にそろえる。1 段目で定数のポインタ (IP_DEAD =
// (ipc_port_t)~0 など) を窓の形にした後、最適化が「p != IP_DEAD && p」のようなポインタの比べを ptrtoint の switch
// に畳むと、case の定数は窓の形のまま残り、実行時の値 (本物の形) と合わなくなる (死んだポートを有効と見た。
// ipc_kmsg_copyout_header)。値の流れは phi と select をたどる (どの入りも変換した値か整数の定数のときだけ)
static bool convFlow(Value *V, const std::set<Value *> &conv, std::map<Value *, int> &memo, unsigned depth = 0)
{
	if (conv.count(V))
		return true;
	auto it = memo.find(V);
	if (it != memo.end())
		return it->second == 1; /* 調べ中 (2) は、循環として真とみなさない */
	if (depth > 16 || !(isa<PHINode>(V) || isa<SelectInst>(V)))
		return false;
	memo[V] = 2;
	bool any = false, ok = true;
	auto in = [&](Value *X) {
		if (isa<ConstantInt>(X))
			return;
		if (X == V) /* 自分への循環 */
			return;
		if (convFlow(X, conv, memo, depth + 1))
			any = true;
		else
			ok = false;
	};
	if (auto *P = dyn_cast<PHINode>(V))
		for (Value *X : P->incoming_values())
			in(X);
	else {
		auto *S = cast<SelectInst>(V);
		in(S->getTrueValue());
		in(S->getFalseValue());
	}
	memo[V] = (ok && any) ? 1 : 0;
	return ok && any;
}

static Constant *realOfWin(ConstantInt *CI)
{
	if (CI->getBitWidth() != 64)
		return nullptr;
	uint64_t v = CI->getZExtValue();
	if (v < WIN_LO || v >= WIN_HI)
		return nullptr;
	return ConstantInt::get(CI->getType(), v + DELTA);
}

static void fixWindowCompares(Function &F, const std::set<Value *> &conv, Counts &N)
{
	if (conv.empty())
		return;
	std::map<Value *, int> memo;
	for (Instruction &I : instructions(F)) {
		if (auto *C = dyn_cast<ICmpInst>(&I)) {
			if (!C->isEquality())
				continue;
			for (unsigned k = 0; k < 2; k++) {
				auto *CI = dyn_cast<ConstantInt>(C->getOperand(k));
				Constant *NV = CI ? realOfWin(CI) : nullptr;
				if (NV && convFlow(C->getOperand(1 - k), conv, memo)) {
					C->setOperand(k, NV);
					N.win_cmp++;
				}
			}
		} else if (auto *S = dyn_cast<SwitchInst>(&I)) {
			if (!isI64(S->getCondition()->getType()) || !convFlow(S->getCondition(), conv, memo))
				continue;
			for (auto Case : S->cases()) {
				auto *NV = dyn_cast_or_null<ConstantInt>(realOfWin(Case.getCaseValue()));
				if (!NV || S->findCaseValue(NV) != S->case_default())
					continue; /* 窓の範囲でない、または同じ値の case がもうある */
				Case.setValue(NV);
				N.win_cmp++;
			}
		} else if ((isa<PHINode>(&I) || isa<SelectInst>(&I)) && isI64(I.getType()) && convFlow(&I, conv, memo)) {
			for (unsigned k = 0; k < I.getNumOperands(); k++) {
				if (isa<SelectInst>(&I) && k == 0)
					continue; /* 条件 */
				auto *CI = dyn_cast<ConstantInt>(I.getOperand(k));
				if (Constant *NV = CI ? realOfWin(CI) : nullptr) {
					I.setOperand(k, NV);
					N.win_cmp++;
				}
			}
		}
	}
}

// 2 段目: 呼び出しと、最適化が作ったキャストを、変換の命令にする
struct WinLast : PassInfoMixin<WinLast> {
	std::map<std::string, GlobalVariable *> sites;

	Constant *site(Module &M, Instruction *I)
	{
		std::string n = siteName(I);
		auto it = sites.find(n);
		if (it != sites.end())
			return it->second;
		Constant *S = ConstantDataArray::getString(M.getContext(), n);
		auto *G = new GlobalVariable(M, S->getType(), true, GlobalValue::PrivateLinkage, S, ".ydkwin.site");
		G->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
		sites[n] = G;
		return G;
	}

	// v が本物の形のポインタか / 窓の形の整数なら ydk_win_leak を呼ぶ (冷たい枝)
	void checkLeak(Module &M, Instruction *At, Value *Bad, Value *V, unsigned kind)
	{
		LLVMContext &Ctx = M.getContext();
		MDBuilder MDB(Ctx);
		Instruction *Then = SplitBlockAndInsertIfThen(Bad, At->getIterator(), false, MDB.createUnlikelyBranchWeights());
		IRBuilder<> B(Then);
		FunctionCallee L = M.getOrInsertFunction(
		    "ydk_win_leak", FunctionType::get(Type::getVoidTy(Ctx),
						      {Type::getInt64Ty(Ctx), Type::getInt32Ty(Ctx), PointerType::get(Ctx, 0)}, false));
		B.CreateCall(L, {V, ConstantInt::get(Type::getInt32Ty(Ctx), kind), site(M, At)});
	}

	Value *lowerP2I(Module &M, Instruction *At, Value *P)
	{
		IRBuilder<> B(At);
		Type *I64 = B.getInt64Ty();
		// 大域の番地 (定数) は窓の中と決まっている
		if (auto *C = dyn_cast<Constant>(P))
			if (globalBased(C))
				return ConstantExpr::getAdd(ConstantExpr::getPtrToInt(C, I64), ConstantInt::get(I64, DELTA));
		Value *I = B.CreatePtrToInt(P, I64, "ydkwin.p");
		if (checkOn()) {
			Value *Bad = B.CreateICmpUGE(I, ConstantInt::get(I64, REAL_LO), "ydkwin.realptr");
			checkLeak(M, At, Bad, I, 1);
			B.SetInsertPoint(At);
		}
		Value *In = B.CreateICmpULT(B.CreateSub(I, ConstantInt::get(I64, WIN_LO)), ConstantInt::get(I64, WIN_HI - WIN_LO),
					    "ydkwin.inwin");
		Value *Add = B.CreateSelect(In, ConstantInt::get(I64, DELTA), ConstantInt::get(I64, 0));
		return B.CreateAdd(I, Add, "ydkwin.real");
	}

	Value *lowerI2P(Module &M, Instruction *At, Value *X, Type *PT)
	{
		IRBuilder<> B(At);
		Type *I64 = B.getInt64Ty();
		auto *XL = dyn_cast<LoadInst>(X);
		// 呼び出しの後のそろえ処理の読み出し (volatile。印のメタデータは最適化で落ちることがある)
		bool fromNorm = XL && (XL->getMetadata("ydkwin.norm") || XL->isVolatile());
		if (checkOn() && !fromNorm) {
			Value *Bad = B.CreateICmpULT(B.CreateSub(X, ConstantInt::get(I64, WIN_LO)),
						     ConstantInt::get(I64, WIN_HI - WIN_LO), "ydkwin.winint");
			checkLeak(M, At, Bad, X, 2);
			B.SetInsertPoint(At);
		}
		Value *In = B.CreateICmpUGE(X, ConstantInt::get(I64, REAL_LO), "ydkwin.isreal");
		Value *Sub = B.CreateSelect(In, ConstantInt::get(I64, DELTA), ConstantInt::get(I64, 0));
		return B.CreateIntToPtr(B.CreateSub(X, Sub, "ydkwin.win"), PT);
	}

	PreservedAnalyses run(Module &M, ModuleAnalysisManager &)
	{
		if (Disable)
			return PreservedAnalyses::all();
		Counts N;
		Function *FP = M.getFunction(P2I), *FI = M.getFunction(I2P);
		Function *RP = M.getFunction(RAWP2I), *RI = M.getFunction(RAWI2P);
		for (Function &F : M) {
			if (F.isDeclaration())
				continue;
			std::vector<Instruction *> work;
			std::set<Value *> convs; /* 実行時の ptrtoint の結果 (本物の形) */
			for (Instruction &I : instructions(F)) {
				if (auto *C = dyn_cast<CallInst>(&I)) {
					Function *T = C->getCalledFunction();
					if (T && (T == FP || T == FI || T == RP || T == RI))
						work.push_back(&I);
				} else if (auto *P = dyn_cast<PtrToIntInst>(&I)) {
					if (isI64(P->getType()) && isPtr0(P->getOperand(0)->getType()))
						work.push_back(&I);
				} else if (auto *Q = dyn_cast<IntToPtrInst>(&I)) {
					if (isPtr0(Q->getType()) && isI64(Q->getOperand(0)->getType()))
						work.push_back(&I);
				}
			}
			for (Instruction *I : work) {
				Value *R;
				bool conv = false;
				if (auto *C = dyn_cast<CallInst>(I)) {
					Function *T = C->getCalledFunction();
					IRBuilder<> B(I);
					if (T == RP)
						R = B.CreatePtrToInt(C->getArgOperand(0), C->getType());
					else if (T == RI)
						R = B.CreateIntToPtr(C->getArgOperand(0), C->getType());
					else if (T == FP)
						R = lowerP2I(M, I, C->getArgOperand(0)), conv = true;
					else
						R = lowerI2P(M, I, C->getArgOperand(0), C->getType());
				} else if (isa<PtrToIntInst>(I)) {
					R = lowerP2I(M, I, I->getOperand(0));
					conv = true;
					N.late_p2i++;
				} else {
					R = lowerI2P(M, I, I->getOperand(0), I->getType());
					N.late_i2p++;
				}
				if (auto *RI = dyn_cast<Instruction>(R))
					RI->setDebugLoc(I->getDebugLoc());
				I->replaceAllUsesWith(R);
				I->eraseFromParent();
				if (conv && isa<Instruction>(R))
					convs.insert(R);
			}
			fixWindowCompares(F, convs, N);
		}
		if (FP && FP->use_empty())
			FP->eraseFromParent();
		if (FI && FI->use_empty())
			FI->eraseFromParent();
		if (RP && RP->use_empty())
			RP->eraseFromParent();
		if (RI && RI->use_empty())
			RI->eraseFromParent();
		printStats(M, "last", N);
		return PreservedAnalyses::none();
	}
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo()
{
	return {LLVM_PLUGIN_API_VERSION, "YdkWin", "1", [](PassBuilder &PB) {
			PB.registerPipelineStartEPCallback(
			    [](ModulePassManager &MPM, OptimizationLevel) { MPM.addPass(WinStart()); });
			PB.registerOptimizerLastEPCallback(
			    [](ModulePassManager &MPM, OptimizationLevel, ThinOrFullLTOPhase) { MPM.addPass(WinLast()); });
		}};
}
