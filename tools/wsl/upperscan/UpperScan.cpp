// SPDX-License-Identifier: MIT
//
// yadokari-xnu: 上位ビットの前提を探す LLVM のパス (調べるための道具。internal/design/x1-plan.md の「上位ビットの対策の比較」)。
//
// XNU のカーネルの番地は、本物では上半分 (0xFFFFFF80...)、yadokari-xnu では下半分の窓 (0x0F7F80000000〜) にある。
// 窓の番地は本物と下 44 ビットが一致する (本物 = 窓 | 0xFFFFF00000000000)。番地の値のビット 44 以上に効く演算は、
// 窓と本物で結果が変わりうる。このパスは IR (既定は最適化の前の IR にインライン展開と SROA だけを掛けたもの。
// tools/wsl/upperscan/run.py の STAGE) で、番地らしい整数の上のそういう演算を拾って 1 行ずつ出す。
//
// 番地らしい整数 (起点からの伝播は関数の中だけ。メモリと呼び出しは通らない。値を変えない空のインラインアセンブリと
// llvm.expect は通る):
//   fw: 使う側へ。起点は、ポインタを整数にした値 (ptrtoint) と、番地の型 (vm_offset_t、uintptr_t など。デバッグ情報の
//       typedef の名前) の変数に入る値。2 つの番地の差は窓でも本物でも同じなので、そこで止める
//   bw: 元へ。起点は、整数をポインタにする値 (inttoptr)、番地の型の戻り値、番地の型の変数に入る値
// 起点が漏れていないかを測るため、環境変数 UPSCAN_ALL=1 のときは、定数の形だけで決まる規則 (andmix、orhi、lshrhi、
// cmphi) を、番地らしいかどうかに関係なく全部の 64 ビットの命令に掛け、向きを all として出す。
//
// 拾う演算 (規則):
//   ashr     算術右シフト (符号を上に広げる)
//   sext     符号拡張
//   scmp     符号つきの比較
//   andmix   AND の定数のビット 44〜63 が全部 0 でも全部 1 でもない (例: ビット 47 の印、上の 2 ビット)
//   orhi     OR / XOR の定数のビット 44〜63 に 1 がある (上のビットを作る)
//   lshrhi   44 以上の論理右シフト (上のビットを読む)
//   cmphi    2^44 以上の定数との比較
//   pack     右シフトして 64 ビットより狭くする所で、詰めた値にビット 44 以上が入る (情報。窓と本物で詰めた値が違う)
//
// 案 A (ポインタと整数の境目で変換するパス) の見積もりのための数も出す:
//   ptrtoint / inttoptr の命令の数、定数式の ptrtoint の数、整数を返すインラインアセンブリの数、
//   ポインタの入れ物 (構造体の欄、ローカル変数、大域変数。構造体なら先頭の欄で近似) を整数で読み書きする所
//   (pun。境目を通らずに窓の番地が整数になる) の数と場所。インラインアセンブリはポインタを受け取るものに [ptr] を付ける
//
// 出力 (標準エラー、タブ区切り):
//   UPS <規則> <fw|bw> <ファイル>:<行>:<列> <外側の関数>
//   UPPUN <ld|st> <ファイル>:<行>:<列> <外側の関数>
//   UPASM <アセンブリの先頭> <ファイル>:<行>:<列>
//   UPSTAT <モジュール> ptrtoint=<n> inttoptr=<n> cptrtoint=<n> asm=<n> passthru=<fw が通った値を変えない呼び出しの数>
#include "llvm/IR/Constants.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugProgramInstruction.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include <set>
#include <vector>

using namespace llvm;

namespace {

constexpr unsigned kHighBit = 44;

// 値をそのまま返す呼び出し: 空のインラインアセンブリ (最適化の壁。整数を受けて整数を返す) と llvm.expect
bool isPassThroughCall(const Instruction *I) {
	auto *CB = dyn_cast<CallBase>(I);
	if (!CB || !CB->getType()->isIntegerTy()) {
		return false;
	}
	if (CB->isInlineAsm()) {
		return cast<InlineAsm>(CB->getCalledOperand())->getAsmString().empty();
	}
	if (const Function *F = CB->getCalledFunction()) {
		Intrinsic::ID id = F->getIntrinsicID();
		return id == Intrinsic::expect || id == Intrinsic::expect_with_probability;
	}
	return false;
}

bool isIntOp(const Instruction *I) {
	if (isa<BinaryOperator>(I) || isPassThroughCall(I)) {
		return true;
	}
	switch (I->getOpcode()) {
	case Instruction::Trunc:
	case Instruction::ZExt:
	case Instruction::SExt:
	case Instruction::Select:
	case Instruction::PHI:
	case Instruction::Freeze:
		return true;
	default:
		return false;
	}
}

// 64 ビットの定数のビット 44〜63
uint64_t highPart(uint64_t c) { return c >> kHighBit; }
constexpr uint64_t kHighAll = (1ull << (64 - kHighBit)) - 1;

std::string where(const Instruction *I) {
	const DebugLoc &DL = I->getDebugLoc();
	if (!DL) {
		return "?:0:0";
	}
	const DILocation *L = DL.get();
	std::string f = L->getFilename().str();
	if (!f.empty() && f[0] != '/') {
		std::string d = L->getDirectory().str();
		if (!d.empty()) {
			f = d + "/" + f;
		}
	}
	return f + ":" + std::to_string(L->getLine()) + ":" + std::to_string(L->getColumn());
}

const ConstantInt *constOperand(const Instruction *I, unsigned idx) {
	return dyn_cast<ConstantInt>(I->getOperand(idx));
}

struct Scanner {
	raw_ostream &OS;
	unsigned nPtrToInt = 0, nIntToPtr = 0, nConstPtrToInt = 0, nAsm = 0, nPassThru = 0;

	explicit Scanner(raw_ostream &OS) : OS(OS) {}

	void report(const char *rule, const char *dir, const Instruction *I, const Function &F) {
		OS << "UPS\t" << rule << "\t" << dir << "\t" << where(I) << "\t" << F.getName() << "\n";
	}

	// constOnly: 定数の形だけで決まる規則だけを見る (UPSCAN_ALL の all)
	void check(const Instruction *I, const char *dir, const Function &F, bool constOnly = false) {
		unsigned op = I->getOpcode();
		const ConstantInt *C = nullptr;
		if (constOnly && (op == Instruction::AShr || op == Instruction::SExt || op == Instruction::Trunc)) {
			return;
		}
		switch (op) {
		case Instruction::AShr:
			report("ashr", dir, I, F);
			break;
		case Instruction::SExt:
			report("sext", dir, I, F);
			break;
		case Instruction::ICmp: {
			auto *Cmp = cast<ICmpInst>(I);
			if (Cmp->isSigned() && !constOnly) {
				report("scmp", dir, I, F);
			}
			for (unsigned k = 0; k < 2; k++) {
				if ((C = constOperand(I, k)) && C->getBitWidth() == 64 && highPart(C->getZExtValue()) != 0) {
					report("cmphi", dir, I, F);
					break;
				}
			}
			break;
		}
		case Instruction::And:
			for (unsigned k = 0; k < 2; k++) {
				if ((C = constOperand(I, k)) && C->getBitWidth() == 64) {
					uint64_t h = highPart(C->getZExtValue());
					if (h != 0 && h != kHighAll) {
						report("andmix", dir, I, F);
					}
				}
			}
			break;
		case Instruction::Or:
		case Instruction::Xor:
			for (unsigned k = 0; k < 2; k++) {
				if ((C = constOperand(I, k)) && C->getBitWidth() == 64 && highPart(C->getZExtValue()) != 0) {
					report("orhi", dir, I, F);
				}
			}
			break;
		case Instruction::LShr:
			if ((C = constOperand(I, 1)) && I->getType()->isIntegerTy(64) && C->getZExtValue() >= kHighBit) {
				report("lshrhi", dir, I, F);
			}
			break;
		case Instruction::Trunc: {
			// trunc (lshr/ashr x, n) to iW: 詰めた値に元のビット n .. n+W-1 が入る
			auto *Src = dyn_cast<BinaryOperator>(I->getOperand(0));
			if (Src && (Src->getOpcode() == Instruction::LShr || Src->getOpcode() == Instruction::AShr)) {
				if (auto *S = dyn_cast<ConstantInt>(Src->getOperand(1))) {
					unsigned w = I->getType()->getIntegerBitWidth();
					if (S->getZExtValue() + w > kHighBit && S->getZExtValue() < kHighBit) {
						report("pack", dir, I, F);
					}
				}
			}
			break;
		}
		default:
			break;
		}
	}

	// 読み書きする所のメモリの型 (構造体の欄、ローカル変数、大域変数)。union などの構造体なら先頭の欄
	static Type *storageType(const Value *P) {
		Type *T = nullptr;
		if (auto *G = dyn_cast<GEPOperator>(P)) {
			if (G->getSourceElementType()->isStructTy()) {
				T = G->getResultElementType();
			}
		} else if (auto *A = dyn_cast<AllocaInst>(P)) {
			T = A->getAllocatedType();
		} else if (auto *GV = dyn_cast<GlobalVariable>(P)) {
			T = GV->getValueType();
		}
		while (T && T->isStructTy() && T->getStructNumElements() > 0) {
			T = T->getStructElementType(0);
		}
		return T;
	}

	static bool punned(Type *storage, Type *access) {
		return storage && ((storage->isPointerTy() && access->isIntegerTy(64)) ||
		                   (storage->isIntegerTy(64) && access->isPointerTy()));
	}

	// 番地を入れる型 (typedef の名前で見る)
	static bool isAddrType(const DIType *T) {
		static const std::set<std::string> names = {
			"vm_offset_t", "vm_address_t", "vm_map_offset_t", "vm_map_address_t", "mach_vm_address_t",
			"mach_vm_offset_t", "uintptr_t", "intptr_t", "pointer_t", "event64_t",
		};
		for (int depth = 0; T && depth < 16; depth++) {
			auto *D = dyn_cast<DIDerivedType>(T);
			if (!D) {
				return false;
			}
			unsigned tag = D->getTag();
			if (tag == dwarf::DW_TAG_typedef) {
				if (names.count(D->getName().str())) {
					return true;
				}
			} else if (tag != dwarf::DW_TAG_const_type && tag != dwarf::DW_TAG_volatile_type &&
			    tag != dwarf::DW_TAG_atomic_type) {
				return false;
			}
			T = D->getBaseType();
		}
		return false;
	}

	static bool stopsTaint(const Instruction *I) {
		switch (I->getOpcode()) {
		case Instruction::Mul:
		case Instruction::UDiv:
		case Instruction::SDiv:
		case Instruction::URem:
		case Instruction::SRem:
			return true;
		default:
			return false;
		}
	}

	void scanFunction(Function &F) {
		std::set<const Value *> fw, bw;
		std::vector<const Value *> work;
		auto addFw = [&](const Value *V) {
			if (V->getType()->isIntegerTy() && fw.insert(V).second) {
				work.push_back(V);
			}
		};

		for (Instruction &I : instructions(F)) {
			if (isa<PtrToIntInst>(I)) {
				nPtrToInt++;
				addFw(&I);
			} else if (isa<IntToPtrInst>(I)) {
				nIntToPtr++;
			}
			for (const Use &U : I.operands()) {
				if (auto *CE = dyn_cast<ConstantExpr>(U.get())) {
					if (CE->getOpcode() == Instruction::PtrToInt) {
						nConstPtrToInt++;
						// 定数式の ptrtoint を使う命令も fw の起点にする
						if (isIntOp(&I)) {
							addFw(&I);
						}
					}
				}
			}
			if (auto *CB = dyn_cast<CallBase>(&I)) {
				if (CB->isInlineAsm() && (CB->getType()->isIntegerTy() || CB->getType()->isStructTy())) {
					nAsm++;
					std::string a = cast<InlineAsm>(CB->getCalledOperand())->getAsmString().str();
					for (char &c : a) {
						if (c == '\n' || c == '\t') {
							c = ' ';
						}
					}
					// ポインタを受け取って整数を返す (境目を通らずにポインタが整数になる) か
					bool ptrIn = false;
					for (const Use &U : CB->args()) {
						ptrIn |= U->getType()->isPointerTy();
					}
					OS << "UPASM\t" << (ptrIn ? "[ptr] " : "") << a.substr(0, 48) << "\t" << where(&I) << "\n";
				}
			}
			// pun: ポインタの入れ物を整数で読み書き、整数の入れ物をポインタで読み書き
			if (auto *LI = dyn_cast<LoadInst>(&I)) {
				if (punned(storageType(LI->getPointerOperand()), LI->getType())) {
					OS << "UPPUN\tld\t" << where(&I) << "\t" << F.getName() << "\n";
				}
			} else if (auto *SI = dyn_cast<StoreInst>(&I)) {
				if (punned(storageType(SI->getPointerOperand()), SI->getValueOperand()->getType())) {
					OS << "UPPUN\tst\t" << where(&I) << "\t" << F.getName() << "\n";
				}
			}
			// 番地の型の変数に入る値 (デバッグ情報): 使う側 (fw) と元 (bw) の両方の起点
			for (DbgVariableRecord &DVR : filterDbgVars(I.getDbgRecordRange())) {
				if (DVR.getVariable() && isAddrType(DVR.getVariable()->getType())) {
					for (Value *V : DVR.location_ops()) {
						if (V && V->getType()->isIntegerTy(64) && !isa<Constant>(V)) {
							addFw(V);
							bw.insert(V);
						}
					}
				}
			}
		}
		// 番地の型を返す関数の戻り値: 元 (bw) の起点
		bool retAddr = false;
		if (DISubprogram *SP = F.getSubprogram()) {
			if (auto *ST = SP->getType()) {
				auto TA = ST->getTypeArray();
				retAddr = TA.size() > 0 && isAddrType(TA[0]);
			}
		}

		// fw: 使う側へ。2 つの番地の差 (sub の両方が fw) は窓でも本物でも同じなので止める
		std::vector<const Instruction *> subs;
		for (;;) {
			while (!work.empty()) {
				const Value *V = work.back();
				work.pop_back();
				for (const User *U : V->users()) {
					auto *UI = dyn_cast<Instruction>(U);
					if (!UI) {
						continue;
					}
					if (isa<ICmpInst>(UI)) {
						fw.insert(UI);
					} else if (UI->getOpcode() == Instruction::Sub) {
						subs.push_back(UI);
					} else if (isIntOp(UI) && !stopsTaint(UI)) {
						if (isPassThroughCall(UI) && !fw.count(UI)) {
							nPassThru++;
						}
						addFw(UI);
					}
				}
			}
			bool more = false;
			for (const Instruction *S : subs) {
				if (fw.count(S)) {
					continue;
				}
				bool a = fw.count(S->getOperand(0)), b = fw.count(S->getOperand(1));
				if (a && !b) {
					addFw(S);
					more = true;
				}
			}
			if (!more) {
				break;
			}
		}

		// bw: inttoptr と、番地の型の戻り値の元へ
		std::set<const Value *> bwSeeds(bw.begin(), bw.end());
		std::set<const Value *> bwUsed; // 番地として使われる値 (inttoptr の元、番地の型の戻り値)
		for (Instruction &I : instructions(F)) {
			if (isa<IntToPtrInst>(I)) {
				bwUsed.insert(I.getOperand(0));
			} else if (auto *R = dyn_cast<ReturnInst>(&I); R && retAddr && R->getReturnValue()) {
				bwUsed.insert(R->getReturnValue());
			}
		}
		bwSeeds.insert(bwUsed.begin(), bwUsed.end());
		for (const Value *V : bwSeeds) {
			bw.insert(V);
			work.push_back(V);
		}
		while (!work.empty()) {
			auto *I = dyn_cast<Instruction>(work.back());
			work.pop_back();
			if (!I || !isIntOp(I) || stopsTaint(I)) {
				continue;
			}
			unsigned n = I->getOpcode() == Instruction::Sub ? 1 : I->getNumOperands();
			for (unsigned k = 0; k < n; k++) {
				const Value *O = I->getOperand(k);
				if (isa<Instruction>(O) && O->getType()->isIntegerTy() && bw.insert(O).second) {
					work.push_back(O);
				}
			}
		}
		// fw は、番地らしい値を受け取る命令だけを見る (起点そのもの、たとえば番地の型の変数に入れる
		// (uintptr_t)(int)x の符号拡張は、番地を作る所ではない)
		for (const Value *V : fw) {
			auto *I = dyn_cast<Instruction>(V);
			if (!I) {
				continue;
			}
			bool fromAddr = false;
			for (const Use &U : I->operands()) {
				fromAddr |= fw.count(U.get()) > 0;
			}
			if (fromAddr) {
				check(I, "fw", F);
			}
		}
		for (const Value *V : bw) {
			auto *I = dyn_cast<Instruction>(V);
			if (!I || fw.count(I)) {
				continue;
			}
			// bw の符号拡張は、それ自体が番地の一部になるとき (左シフトされる、番地として使われる) だけ。
			// 番地に足す差 (base + (long)idx) の符号拡張は窓でも本物でも同じ
			if (I->getOpcode() == Instruction::SExt) {
				bool addrPart = bwUsed.count(I);
				for (const User *U : I->users()) {
					if (auto *UI = dyn_cast<Instruction>(U); UI && UI->getOpcode() == Instruction::Shl) {
						addrPart = true;
					}
				}
				if (!addrPart) {
					continue;
				}
			}
			check(I, "bw", F);
		}
		if (getenv("UPSCAN_ALL")) {
			for (const Instruction &I : instructions(F)) {
				if (!fw.count(&I) && !bw.count(&I) && I.getNumOperands() > 0 &&
				    I.getOperand(0)->getType()->isIntegerTy(64)) {
					check(&I, "all", F, true);
				}
			}
		}
	}

	void scanModule(Module &M) {
		for (Function &F : M) {
			if (!F.isDeclaration()) {
				scanFunction(F);
			}
		}
		// 大域の変数の初期値の中の ptrtoint (案 A では足し算の定数に直す所)
		for (GlobalVariable &G : M.globals()) {
			if (G.hasInitializer()) {
				countConstPtrToInt(G.getInitializer());
			}
		}
		OS << "UPSTAT\t" << M.getSourceFileName() << "\tptrtoint=" << nPtrToInt << "\tinttoptr=" << nIntToPtr
		   << "\tcptrtoint=" << nConstPtrToInt << "\tasm=" << nAsm << "\tpassthru=" << nPassThru << "\n";
	}

	void countConstPtrToInt(const Constant *C) {
		std::vector<const Constant *> st{C};
		std::set<const Constant *> seen;
		while (!st.empty()) {
			const Constant *K = st.back();
			st.pop_back();
			if (!seen.insert(K).second) {
				continue;
			}
			if (auto *CE = dyn_cast<ConstantExpr>(K); CE && CE->getOpcode() == Instruction::PtrToInt) {
				nConstPtrToInt++;
			}
			for (const Use &U : K->operands()) {
				if (auto *KC = dyn_cast<Constant>(U.get()); KC && !isa<GlobalValue>(KC)) {
					st.push_back(KC);
				}
			}
		}
	}
};

struct UpperScanPass : PassInfoMixin<UpperScanPass> {
	PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
		Scanner S(errs());
		S.scanModule(M);
		return PreservedAnalyses::all();
	}
	static bool isRequired() { return true; }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo() {
	return {LLVM_PLUGIN_API_VERSION, "UpperScan", "0.1", [](PassBuilder &PB) {
		        PB.registerPipelineParsingCallback(
		            [](StringRef Name, ModulePassManager &MPM, ArrayRef<PassBuilder::PipelineElement>) {
			            if (Name == "upperscan") {
				            MPM.addPass(UpperScanPass());
				            return true;
			            }
			            return false;
		            });
	        }};
}
