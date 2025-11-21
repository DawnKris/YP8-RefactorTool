#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Rewrite/Core/Rewriter.h"
#include "clang/Tooling/CommonOptionsParser.h"
#include "clang/Tooling/Refactoring.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/CommandLine.h"
#include <clang/Frontend/CompilerInstance.h>

#include <unordered_set>

#include "RefactorTool.h"

using namespace clang;
using namespace clang::ast_matchers;
using namespace clang::tooling;

static llvm::cl::OptionCategory ToolCategory("refactor-tool options");

// Метод run вызывается для каждого совпадения с матчем.
// Мы проверяем тип совпадения по bind-именам и применяем рефакторинг.
void RefactorHandler::run(const MatchFinder::MatchResult &Result) {
    auto &Diag = Result.Context->getDiagnostics();
    auto &SM = *Result.SourceManager;  // Получаем SourceManager для проверки isInMainFile

    if (const auto *Dtor = Result.Nodes.getNodeAs<CXXDestructorDecl>("classDecl")) {
        handle_nv_dtor(Dtor, Diag, SM);
    }

    if (const auto *Method = Result.Nodes.getNodeAs<CXXMethodDecl>("methodDecl")) {
        if (!llvm::isa<CXXDestructorDecl>(Method) && Method->size_overridden_methods() > 0 &&
            !Method->hasAttr<OverrideAttr>()) {

            handle_miss_override(Method, Diag, SM);
        }
    }

    if (const auto *LoopVar = Result.Nodes.getNodeAs<VarDecl>("VarDecl")) {
        handle_crange_for(LoopVar, Diag, SM);
    }
}

void RefactorHandler::handle_nv_dtor(const CXXDestructorDecl *Dtor, DiagnosticsEngine &Diag, SourceManager &SM) {
    SourceLocation TildeLoc = Dtor->getLocation();

    if (!SM.isInMainFile(TildeLoc)) {
        return;
    }

    if (Dtor->isVirtual() || Dtor->isImplicit()) {
        return;
    }

    const auto *BaseClass = Dtor->getParent();
    if (!BaseClass) {
        return;
    }

    bool HasDerived = false;
    clang::ASTContext &Ctx = Dtor->getASTContext();
    const auto *TU = Ctx.getTranslationUnitDecl();

    for (const clang::Decl *D : TU->decls()) {
        const auto *Rec = llvm::dyn_cast<clang::CXXRecordDecl>(D);
        if (!Rec) {
            continue;
        }

        const clang::CXXRecordDecl *Def = Rec->getDefinition();
        if (!Def || Def == BaseClass) {
            continue;
        }

        if (Def->isDerivedFrom(BaseClass)) {
            HasDerived = true;
            break;
        }
    }

    if (!HasDerived) {
        return;
    }

    unsigned Offset = SM.getFileOffset(TildeLoc);
    if (!virtualDtorLocations.insert(Offset).second) {
        return;
    }

    Rewrite.InsertTextBefore(TildeLoc, "virtual ");

    const unsigned DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "Объявлен деструктор");
    Diag.Report(Dtor->getLocation(), DiagID);
}

void RefactorHandler::handle_miss_override(const CXXMethodDecl *Method, DiagnosticsEngine &Diag, SourceManager &SM) {
    SourceLocation NameLoc = Method->getNameInfo().getBeginLoc();

    if (!SM.isInMainFile(NameLoc)) {
        return;
    }

    if (NameLoc.isMacroID()) {
        NameLoc = SM.getSpellingLoc(NameLoc);
    }

    SourceLocation NameEndLoc = Method->getNameInfo().getEndLoc();
    if (NameEndLoc.isMacroID()) {
        NameEndLoc = SM.getSpellingLoc(NameEndLoc);
    }

    FileID FID = SM.getFileID(NameEndLoc);
    bool Invalid = false;
    llvm::StringRef Buffer = SM.getBufferData(FID, &Invalid);
    if (Invalid) {
        return;
    }

    const unsigned BufSize = Buffer.size();
    unsigned CurOff = SM.getFileOffset(NameEndLoc);
    if (CurOff >= BufSize) {
        return;
    }

    auto isIdentStart = [](char C) { return std::isalpha(static_cast<unsigned char>(C)) || C == '_'; };
    auto isIdentBody = [](char C) { return std::isalnum(static_cast<unsigned char>(C)) || C == '_'; };

    while (CurOff < BufSize && Buffer[CurOff] != ')') {
        ++CurOff;
    }
    if (CurOff >= BufSize || Buffer[CurOff] != ')') {
        return;
    }

    ++CurOff;
    if (CurOff >= BufSize) {
        return;
    }

    while (CurOff < BufSize) {
        char C = Buffer[CurOff];

        if (std::isspace(static_cast<unsigned char>(C))) {
            ++CurOff;
            continue;
        }

        if (C == '[' && CurOff + 1 < BufSize && Buffer[CurOff + 1] == '[') {
            CurOff += 2;
            while (CurOff + 1 < BufSize && !(Buffer[CurOff] == ']' && Buffer[CurOff + 1] == ']')) {
                ++CurOff;
            }
            if (CurOff + 1 < BufSize) {
                CurOff += 2;
            }
            continue;
        }

        if (C == '&') {
            ++CurOff;
            if (CurOff < BufSize && Buffer[CurOff] == '&') {
                ++CurOff;
            }
            continue;
        }

        if (isIdentStart(C)) {
            unsigned StartId = CurOff;
            ++CurOff;
            while (CurOff < BufSize && isIdentBody(Buffer[CurOff])) {
                ++CurOff;
            }

            llvm::StringRef Word = Buffer.substr(StartId, CurOff - StartId);
            if (Word == "const" || Word == "volatile" || Word == "noexcept" || Word == "final") {
                continue;
            }

            CurOff = StartId;
            break;
        }

        break;
    }

    unsigned InsertOff = CurOff;
    while (InsertOff > 0 && (Buffer[InsertOff - 1] == ' ' || Buffer[InsertOff - 1] == '\t')) {
        --InsertOff;
    }

    SourceLocation InsertLoc = SM.getLocForStartOfFile(FID).getLocWithOffset(InsertOff);

    Rewrite.InsertText(InsertLoc, " override", false, true);

    const unsigned DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "Объявлен метод");
    Diag.Report(Method->getLocation(), DiagID);
}

void RefactorHandler::handle_crange_for(const VarDecl *LoopVar, DiagnosticsEngine &Diag, SourceManager &SM) {
    SourceLocation VarLoc = LoopVar->getLocation();
    if (!SM.isInMainFile(VarLoc)) {
        return;
    }
    if (VarLoc.isMacroID()) {
        VarLoc = SM.getSpellingLoc(VarLoc);
    }

    QualType QT = LoopVar->getType();

    if (!QT.isConstQualified()) {
        return;
    }

    if (QT->isReferenceType()) {
        return;
    }

    if (QT->isFundamentalType()) {
        return;
    }

    const TypeSourceInfo *TSI = LoopVar->getTypeSourceInfo();
    if (!TSI) {
        return;
    }

    TypeLoc TL = TSI->getTypeLoc();
    SourceLocation TypeEndLoc = TL.getEndLoc();
    if (TypeEndLoc.isInvalid()) {
        return;
    }
    if (TypeEndLoc.isMacroID()) {
        TypeEndLoc = SM.getSpellingLoc(TypeEndLoc);
    }

    FileID FID = SM.getFileID(TypeEndLoc);
    bool Invalid = false;
    auto Buffer = SM.getBufferData(FID, &Invalid);
    if (Invalid) {
        return;
    }

    unsigned BufSize = Buffer.size();
    unsigned CurOff = SM.getFileOffset(TypeEndLoc);
    if (CurOff >= BufSize) {
        return;
    }

    while (CurOff < BufSize) {
        char c = Buffer[CurOff];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            ++CurOff;
        } else {
            break;
        }
    }

    SourceLocation InsertLoc = SM.getLocForStartOfFile(FID).getLocWithOffset(CurOff);

    Rewrite.InsertText(InsertLoc, "&", false, true);

    const unsigned DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "Объявлена переменная");
    Diag.Report(LoopVar->getLocation(), DiagID);
}

auto NvDtorMatcher() {
    using namespace clang::ast_matchers;

    return cxxDestructorDecl(isDefinition(), unless(isImplicit()), unless(isVirtual())).bind("classDecl");
}

auto NoOverrideMatcher() {
    using namespace clang::ast_matchers;

    return cxxMethodDecl(isDefinition(), unless(isImplicit())).bind("methodDecl");
}

auto NoRefConstVarInRangeLoopMatcher() {
    using namespace clang::ast_matchers;

    return varDecl(hasAncestor(cxxForRangeStmt()), hasType(isConstQualified()), unless(hasType(referenceType())))
        .bind("VarDecl");
}

// Конструктор принимает Rewriter для изменения кода.
ComplexConsumer::ComplexConsumer(Rewriter &Rewrite) : Handler(Rewrite) {
    // Создаем MatchFinder и добавляем матчеры.
    Finder.addMatcher(NvDtorMatcher(), &Handler);
    Finder.addMatcher(NoOverrideMatcher(), &Handler);
    Finder.addMatcher(NoRefConstVarInRangeLoopMatcher(), &Handler);
}

// Метод HandleTranslationUnit вызывается для каждого файла.
void ComplexConsumer::HandleTranslationUnit(ASTContext &Context) { Finder.matchAST(Context); }

std::unique_ptr<ASTConsumer> CodeRefactorAction::CreateASTConsumer(CompilerInstance &CI, StringRef file) {
    RewriterForCodeRefactor.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
    return std::make_unique<ComplexConsumer>(RewriterForCodeRefactor);
}

bool CodeRefactorAction::BeginSourceFileAction(CompilerInstance &CI) {
    // Инициализируем Rewriter для рефакторинга.
    RewriterForCodeRefactor.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
    return true;  // Возвращаем true, чтобы продолжить обработку файла.
}

void CodeRefactorAction::EndSourceFileAction() {
    // Применяем изменения в файле.
    if (RewriterForCodeRefactor.overwriteChangedFiles()) {
        llvm::errs() << "Error applying changes to files.\n";
    }
}

int main(int argc, const char **argv) {
    // Парсер опций: Обрабатывает флаги командной строки, компиляционные базы данных.
    auto ExpectedParser = CommonOptionsParser::create(argc, argv, ToolCategory);
    if (!ExpectedParser) {
        llvm::errs() << ExpectedParser.takeError();
        return 1;
    }
    CommonOptionsParser &OptionsParser = ExpectedParser.get();
    // Создаем ClangTool
    ClangTool Tool(OptionsParser.getCompilations(), OptionsParser.getSourcePathList());
    // Запускаем RefactorAction.
    return Tool.run(newFrontendActionFactory<CodeRefactorAction>().get());
}
