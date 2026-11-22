#include "transforms/ControlFlowSimplification.h"
#include "transforms/CFGBuilder.h"
#include "ir/Use.h"
#include "ir/Constant.h"
#include "ir/Instruction.h"
#include "ir/BasicBlock.h"
#include "ir/PhiNode.h"
#include "ir/Function.h"
#include "ir/Type.h"
#include <algorithm>
#include <vector>
#include <set>
#include <iostream>

namespace transforms {

bool ControlFlowSimplification::performTransformation(ir::Function& func) {
    bool changed = false;
    
    if (simplifyConstantBranches(func)) {
        changed = true;
        CFGBuilder::run(func);
    }

    if (simplifySingleIncomingPhis(func)) {
        changed = true;
    }
    
    if (eliminateUnreachableBlocks(func)) {
        changed = true;
        CFGBuilder::run(func);
    }

    if (simplifySingleIncomingPhis(func)) {
        changed = true;
    }

    if (mergeBlocks(func)) {
        changed = true;
        CFGBuilder::run(func);
    }
    
    return changed;
}

bool ControlFlowSimplification::simplifySingleIncomingPhis(ir::Function& func) {
    bool changed = false;
    for (auto& bb_ptr : func.getBasicBlocks()) {
        ir::BasicBlock* bb = bb_ptr.get();
        if (!bb) continue;
        if (bb->getPredecessors().size() == 1) {
            ir::BasicBlock* pred = bb->getPredecessors().front();
            auto& instrs = bb->getInstructions();
            auto it = instrs.begin();
            while (it != instrs.end()) {
                if (auto* phi = dynamic_cast<ir::PhiNode*>(it->get())) {
                    ir::Value* val = phi->getIncomingValueForBlock(pred);
                    if (val) {
                        phi->replaceAllUsesWith(val);
                        it = instrs.erase(it);
                        changed = true;
                        continue;
                    }
                }
                ++it;
            }
        }
    }
    return changed;
}

bool ControlFlowSimplification::simplifyConstantBranches(ir::Function& func) {
    bool changed = false;
    for (auto& bb_ptr : func.getBasicBlocks()) {
        ir::BasicBlock* bb = bb_ptr.get();
        if (!bb || bb->getInstructions().empty()) continue;
        ir::Instruction* term = bb->getInstructions().back().get();
        
        if (!isConditionalBranch(term)) {
            continue;
        }

        auto* condConst = dynamic_cast<ir::ConstantInt*>(getConstantCondition(term));
        if (!condConst) {
            continue;
        }

        if (term->getOperands().size() < 2) continue;
        ir::BasicBlock* trueDest = dynamic_cast<ir::BasicBlock*>(term->getOperands()[1]->get());
        ir::BasicBlock* falseDest = (term->getOperands().size() > 2) ? dynamic_cast<ir::BasicBlock*>(term->getOperands()[2]->get()) : nullptr;

        bool condVal = condConst->getValue() != 0;
        if (term->getOpcode() == ir::Instruction::Jz) condVal = !condVal;

        ir::BasicBlock* target = condVal ? trueDest : falseDest;
        ir::BasicBlock* other = condVal ? falseDest : trueDest;

        if (!target) continue;

        auto jmp = std::make_unique<ir::Instruction>(ir::VoidType::get(), ir::Instruction::Jmp, std::vector<ir::Value*>{target}, bb);
        bb->getInstructions().pop_back();
        bb->getInstructions().push_back(std::move(jmp));

        if (other) {
            for (auto& instr : other->getInstructions()) {
                if (!instr) continue;
                if (auto* phi = dynamic_cast<ir::PhiNode*>(instr.get())) {
                    phi->removeIncomingValue(bb);
                } else if (instr->getOpcode() != ir::Instruction::Phi) {
                    break;
                }
            }
        }

        changed = true;
        constant_branches_simplified_++;
    }
    return changed;
}

static void fixupPredecessorBranches(ir::BasicBlock* deadBB) {
    if (!deadBB) return;
    std::vector<ir::Instruction*> users;
    for (ir::Use* use : deadBB->getUseList()) {
        if (!use || !use->getUser()) continue;
        if (auto* inst = dynamic_cast<ir::Instruction*>(use->getUser())) {
            if (inst->getParent() && inst->getParent() != deadBB) {
                if (std::find(users.begin(), users.end(), inst) == users.end()) {
                    users.push_back(inst);
                }
            }
        }
    }

    for (ir::Instruction* userInst : users) {
        ir::BasicBlock* pred = userInst->getParent();
        if (!pred || pred == deadBB) continue;

        ir::Instruction::Opcode op = userInst->getOpcode();
        if (op == ir::Instruction::Jmp) {
            auto& instrs = pred->getInstructions();
            for (auto it = instrs.begin(); it != instrs.end(); ++it) {
                if (it->get() == userInst) {
                    instrs.erase(it);
                    break;
                }
            }
        } else if (op == ir::Instruction::Br || op == ir::Instruction::Jnz || op == ir::Instruction::Jz) {
            if (userInst->getOperands().size() >= 3) {
                ir::Value* trueTarget = userInst->getOperands()[1] ? userInst->getOperands()[1]->get() : nullptr;
                ir::Value* falseTarget = userInst->getOperands()[2] ? userInst->getOperands()[2]->get() : nullptr;
                ir::Value* aliveTarget = (trueTarget == deadBB) ? falseTarget : trueTarget;
                if (aliveTarget && aliveTarget != deadBB) {
                    auto jmp = std::make_unique<ir::Instruction>(
                        ir::VoidType::get(), ir::Instruction::Jmp, std::vector<ir::Value*>{aliveTarget}, pred
                    );
                    auto& instrs = pred->getInstructions();
                    for (auto it = instrs.begin(); it != instrs.end(); ++it) {
                        if (it->get() == userInst) {
                            *it = std::move(jmp);
                            break;
                        }
                    }
                }
            }
        }
    }
}

bool ControlFlowSimplification::eliminateUnreachableBlocks(ir::Function& func) {
    if (func.getBasicBlocks().empty()) return false;
    CFGBuilder::run(func);
    
    std::set<ir::BasicBlock*> reachable;
    std::vector<ir::BasicBlock*> worklist;
    
    ir::BasicBlock* entry = func.getBasicBlocks().front().get();
    reachable.insert(entry);
    worklist.push_back(entry);
    
    while (!worklist.empty()) {
        ir::BasicBlock* curr = worklist.back();
        worklist.pop_back();
        
        if (!curr) continue;
        for (auto* next : curr->getSuccessors()) {
            if (next) {
                if (reachable.insert(next).second) {
                    worklist.push_back(next);
                }
            }
        }
    }
    
    bool changed = false;
    auto& blocks = func.getBasicBlocks();
    auto it = blocks.begin();
    if (it != blocks.end()) ++it; 
    
    while (it != blocks.end()) {
        ir::BasicBlock* bb = it->get();
        if (reachable.find(bb) == reachable.end()) {
            if (!bb->getInstructions().empty()) {
                ir::Instruction* term = bb->getInstructions().back().get();
                for (auto& op : term->getOperands()) {
                    if (!op) continue;
                    if (auto* succ = dynamic_cast<ir::BasicBlock*>(op->get())) {
                        for (auto& instr : succ->getInstructions()) {
                            if (auto* phi = dynamic_cast<ir::PhiNode*>(instr.get())) {
                                phi->removeIncomingValue(bb);
                            } else if (instr->getOpcode() != ir::Instruction::Phi) {
                                break;
                            }
                        }
                    }
                }
            }
            fixupPredecessorBranches(bb);
            for (auto* pred : bb->getPredecessors()) {
                pred->removeSuccessor(bb);
            }
            for (auto* succ : bb->getSuccessors()) {
                succ->removePredecessor(bb);
            }
            it = blocks.erase(it);
            changed = true;
            unconditional_branches_eliminated_++;
        } else {
            ++it;
        }
    }
    return changed;
}

bool ControlFlowSimplification::mergeBlocks(ir::Function& func) {
    bool changed = false;
    auto& blocks = func.getBasicBlocks();
    if (blocks.empty()) return false;

    bool block_changed = true;
    while (block_changed) {
        block_changed = false;
        for (auto it = blocks.begin(); it != blocks.end(); ++it) {
            ir::BasicBlock* bb = it->get();
            if (!bb || bb->getInstructions().empty()) continue;
            
            if (!hasOneSuccessor(bb)) continue;
            ir::BasicBlock* succ = getSuccessor(bb);
            if (!succ || succ == bb) continue;
            if (!canMergeBlocks(bb, succ, func)) continue;

            // Explicitly terminated successors retain the same outgoing edges
            // after their instructions move. Update just those edges, rather
            // than rebuilding every block after every merge. Fallthrough and
            // malformed blocks still use the full builder.
            ir::Instruction* firstTerminator = nullptr;
            for (auto& instruction : succ->getInstructions()) {
                auto op = instruction->getOpcode();
                if (op == ir::Instruction::Ret || op == ir::Instruction::Jmp ||
                    op == ir::Instruction::Br || op == ir::Instruction::Jnz) {
                    firstTerminator = instruction.get();
                    break;
                }
            }
            bool explicitExit = firstTerminator &&
                firstTerminator == succ->getInstructions().back().get();
            auto outgoing = succ->getSuccessors();
            if (explicitExit) {
                bb->clearSuccessors();
                for (auto* target : outgoing) target->removePredecessor(succ);
            }
            mergeBlocksImpl(bb, succ, func);
            if (explicitExit) {
                for (auto* target : outgoing) {
                    if (target == succ) target = bb;
                    bb->addSuccessor(target);
                    target->addPredecessor(bb);
                }
            } else {
                CFGBuilder::run(func);
            }
            changed = true;
            block_changed = true;
            blocks_merged_++;
            break;
        }
    }
    return changed;
}

bool ControlFlowSimplification::hasOnePredecessor(ir::BasicBlock* block, ir::Function& func) {
    if (!block) return false;
    return block->getPredecessors().size() == 1;
}

bool ControlFlowSimplification::canMergeBlocks(ir::BasicBlock* pred, ir::BasicBlock* succ, ir::Function& func) {
    if (!pred || !succ) return false;
    if (succ == func.getBasicBlocks().front().get()) return false;
    if (pred->getInstructions().empty()) return false;
    if (!isUnconditionalBranch(pred->getInstructions().back().get())) return false;
    if (!hasOnePredecessor(succ, func)) return false;
    for (auto& instr : succ->getInstructions()) {
        if (dynamic_cast<ir::PhiNode*>(instr.get())) return false;
    }
    return true;
}

void ControlFlowSimplification::mergeBlocksImpl(ir::BasicBlock* pred, ir::BasicBlock* succ, ir::Function& func) {
    if (!pred || !succ) return;
    if (pred->getInstructions().empty()) return;

    succ->replaceAllUsesWith(pred);

    auto& predInstrs = pred->getInstructions();
    for (auto it = predInstrs.begin(); it != predInstrs.end(); ++it) {
        if (*it && isUnconditionalBranch(it->get())) {
            predInstrs.erase(it);
            break;
        }
    }

    auto& succInstrs = succ->getInstructions();
    while (!succInstrs.empty()) {
        if (auto* phi = dynamic_cast<ir::PhiNode*>(succInstrs.front().get())) {
            ir::Value* val = phi->getIncomingValueForBlock(pred);
            if (val) {
                phi->replaceAllUsesWith(val);
            }
            succInstrs.erase(succInstrs.begin());
            continue;
        }

        ir::Instruction* moved = succInstrs.front().get();
        moved->setParent(pred);
        pred->getInstructions().push_back(std::move(succInstrs.front()));
        succInstrs.erase(succInstrs.begin());
    }

    auto& blocks = func.getBasicBlocks();
    for (auto it = blocks.begin(); it != blocks.end(); ++it) {
        if (it->get() == succ) {
            blocks.erase(it);
            return;
        }
    }
}

bool ControlFlowSimplification::hasOneSuccessor(ir::BasicBlock* block) {
    if (!block) return false;
    return block->getSuccessors().size() == 1;
}

ir::BasicBlock* ControlFlowSimplification::getSuccessor(ir::BasicBlock* block) {
    if (!block || block->getSuccessors().empty()) return nullptr;
    return block->getSuccessors().front();
}

std::vector<ir::BasicBlock*> ControlFlowSimplification::getPredecessors(ir::BasicBlock* block, ir::Function& func) {
    if (!block) return {};
    return block->getPredecessors();
}

bool ControlFlowSimplification::isTerminator(ir::Instruction* instr) {
    if (!instr) return false;
    switch (instr->getOpcode()) {
        case ir::Instruction::Ret:
        case ir::Instruction::Jmp:
        case ir::Instruction::Jnz:
        case ir::Instruction::Jz:
        case ir::Instruction::Br:
        case ir::Instruction::Hlt:
            return true;
        default:
            return false;
    }
}

bool ControlFlowSimplification::isUnconditionalBranch(ir::Instruction* instr) {
    return instr && instr->getOpcode() == ir::Instruction::Jmp;
}

bool ControlFlowSimplification::isConditionalBranch(ir::Instruction* instr) {
    if (!instr) return false;
    ir::Instruction::Opcode op = instr->getOpcode();
    return op == ir::Instruction::Br || op == ir::Instruction::Jnz || op == ir::Instruction::Jz;
}

ir::Constant* ControlFlowSimplification::getConstantCondition(ir::Instruction* branch) {
    if (!isConditionalBranch(branch) || branch->getOperands().empty() || !branch->getOperands()[0]) {
        return nullptr;
    }
    return dynamic_cast<ir::Constant*>(branch->getOperands()[0]->get());
}

} // namespace transforms
