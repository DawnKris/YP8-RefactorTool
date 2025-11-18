#include "../include/RefactorTool.h"
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Rewrite/Core/Rewriter.h>
#include <clang/Tooling/Tooling.h>
#include <gtest/gtest.h>

using namespace clang;
using namespace clang::tooling;

class TestRefactorAction : public ASTFrontendAction {
public:
    explicit TestRefactorAction(std::string &Out) : OutText(Out) {}

    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI, llvm::StringRef file) override {
        Rewrite.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
        return std::make_unique<ComplexConsumer>(Rewrite);
    }

    void EndSourceFileAction() override {
        const SourceManager &SM = Rewrite.getSourceMgr();
        FileID FID = SM.getMainFileID();
        if (Rewrite.buffer_begin() == Rewrite.buffer_end()) {
            llvm::StringRef Buf = SM.getBufferData(FID);
            OutText.assign(Buf.begin(), Buf.end());
            return;
        }
        std::string Tmp;
        llvm::raw_string_ostream OS(Tmp);
        Rewrite.getEditBuffer(FID).write(OS);
        OS.flush();
        OutText = std::move(Tmp);
    }

private:
    Rewriter Rewrite;
    std::string &OutText;
};

static std::string runRefactorOnCode(llvm::StringRef Code) {
    std::string Result;
    auto Action = std::make_unique<TestRefactorAction>(Result);
    bool Ok = runToolOnCode(std::move(Action), Code, "input.cpp");
    if (!Ok) {
        throw std::runtime_error("runToolOnCode failed");
    }
    return Result;
}

static int countSubstr(const std::string &s, const std::string &what) {
    if (what.empty())
        return 0;
    int cnt = 0;
    std::size_t pos = 0;
    while ((pos = s.find(what, pos)) != std::string::npos) {
        ++cnt;
        pos += what.size();
    }
    return cnt;
}

TEST(RefactorTool, AddsVirtualToBaseDtor) {
    const char *code = R"cpp(
        struct Base {
            ~Base() {}
        };

        struct Derived : Base {};
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_NE(out.find("virtual ~Base()"), std::string::npos);
}

TEST(RefactorTool, DoesNotTouchStandaloneDtor) {
    const char *code = R"cpp(
        struct Standalone {
            ~Standalone() {}
        };
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_EQ(out.find("virtual ~Standalone()"), std::string::npos);
}

TEST(RefactorTool, AddsOverrideToOverriddenMethod) {
    const char *code = R"cpp(
        struct Base {
            virtual void func();
        };

        struct Derived : Base {
            void func() {}
        };
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_NE(out.find("void func() override"), std::string::npos);
}

TEST(RefactorTool, DoesNotDuplicateOverride) {
    const char *code = R"cpp(
        struct Base {
            virtual void func();
        };

        struct Derived : Base {
            void func() override {}
        };
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_EQ(countSubstr(out, "override"), 1);
}

TEST(RefactorTool, AddsRefInConstRangeFor) {
    const char *code = R"cpp(
        #include <vector>

        struct CustomType { int x; };

        void process() {
            std::vector<CustomType> vec;
            for (const CustomType x : vec) {
                (void)x;
            }
        }
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_NE(out.find("for (const CustomType& x : vec)"), std::string::npos);
}

TEST(RefactorTool, DoesNotChangeFundamentalRangeFor) {
    const char *code = R"cpp(
        #include <vector>

        void process() {
            std::vector<int> v = {1, 2};
            for (const int x : v) {
                (void)x;
            }
        }
    )cpp";

    std::string out = runRefactorOnCode(code);
    EXPECT_NE(out.find("for (const int x : v)"), std::string::npos);
    EXPECT_EQ(out.find("for (const int& x : v)"), std::string::npos);
}
