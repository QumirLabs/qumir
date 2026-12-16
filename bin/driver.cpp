#include <cstring>
#include <algorithm>
#include <iostream>
#include <fstream>
#include <cstdlib>

#include <qumir/semantics/kumir/pipeline.h>
#include <qumir/ir/builder.h>
#include <qumir/semantics/name_resolution/name_resolver.h>
#include <qumir/frontend/frontend.h>
#include <qumir/frontend/transformed_ast.h>
#include <qumir/codegen/llvm/llvm_asm_printer.h>
#include <qumir/codegen/llvm/llvm_backend.h>
#include <qumir/codegen/llvm/llvm_codegen.h>
#include <qumir/codegen/llvm/llvm_initializer.h>
#ifdef QUMIR_ENABLE_TPDE
#include <qumir/codegen/tpde/tpde_backend.h>
#endif
#include <qumir/modules/builtins/builtins.h>
#include <qumir/modules/system/system.h>
#include <qumir/modules/turtle/turtle.h>
#include <qumir/modules/robot/robot.h>
#include <qumir/modules/drawer/drawer.h>
#include <qumir/modules/painter/painter.h>
#include <qumir/modules/colors/colors.h>
#include <qumir/modules/keyboard/keyboard.h>
#include <sstream>
#include <string>
#include <filesystem>
#include <unordered_set>

#include <sys/wait.h>
#include <thread>

#ifdef _WIN32
static constexpr std::string A_OUT = "a.exe";
#else
static constexpr std::string A_OUT = "a.out";
#endif

using namespace NQumir;

namespace {

struct TModuleConfig {
    std::vector<std::string> Paths;
    std::vector<std::string> Files;
    bool IncludeDebugRuntime = false;
};

NFrontend::TFrontendOptions FrontendOptions(
    const std::string& inputFile,
    bool coreInput,
    const TModuleConfig& modules,
    NIR::TDebugOptions debugOptions = {})
{
    return {
        .CoreInput = coreInput,
        // qumirc leaves name resolution to the transforms.
        .ResolveCoreInput = false,
        .ModuleSearchPaths = modules.Paths,
        .ModuleFiles = modules.Files,
        .IncludeDebugRuntime = modules.IncludeDebugRuntime,
        .SourceFilePath = inputFile == "-"
            ? ""
            : inputFile,
        .DebugOptions = debugOptions,
    };
}

// Registers the standard module set into the resolver and keeps the instances
// alive in the returned vector. qumirc is a host: it provides the System
// runtime as the prelude. For the Kumir frontend it also registers the legacy
// module aliases (e.g. "Файлы" -> "System").
std::vector<std::shared_ptr<NRegistry::IModule>> SetupModules(
    NSemantics::TNameResolver& r, bool coreInput) {
    std::vector<std::shared_ptr<NRegistry::IModule>> modules = {
        std::make_shared<NRegistry::BuiltinsModule>(r.Types()),
        std::make_shared<NRegistry::SystemModule>(r.Types()),
        std::make_shared<NRegistry::TurtleModule>(r.Types()),
        std::make_shared<NRegistry::RobotModule>(r.Types()),
        std::make_shared<NRegistry::DrawerModule>(r.Types()),
        std::make_shared<NRegistry::PainterModule>(r.Types()),
        std::make_shared<NRegistry::ColorsModule>(r.Types()),
        std::make_shared<NRegistry::KeyboardModule>(r.Types()),
    };
    for (const auto& mod : modules) {
        r.RegisterModule(mod.get());
    }
    // Like the runners: Builtins is always imported, independent of the frontend.
    (void)r.ImportModule(NRegistry::BuiltinsModule::ModuleName);
    (void)r.ImportModule("System");
    if (!coreInput) {
        for (const auto& [alias, canonical] : NSemantics::NKumir::ModuleAliases()) {
            r.RegisterModuleAlias(alias, canonical);
        }
    }
    return modules;
}

// Set before Transform, which folds builtin::sizeof with the target's pointer size.
void ConfigureTarget(NIR::TModule& module, int targetBits) {
    if (targetBits != 0) {
        module.Types.SetPointerSize(targetBits / 8);
        module.AsyncMode = "coroutine";
    }
}

// Runs the frontend up to the IR module; prints the error on failure.
bool LowerInput(NFrontend::TFrontend& frontend, std::istream& in, int targetBits) {
    auto expected = frontend.Parse(in);
    if (!expected.has_value()) {
        std::cerr << expected.error().ToString() << std::endl;
        return false;
    }
    auto ast = std::move(expected.value());

    ConfigureTarget(frontend.GetModule(), targetBits);
    auto error = frontend.Transform(ast);
    if (!error) {
        std::cerr << error.error().ToString() << "\n";
        return false;
    }

    auto lowerResult = frontend.Lower(ast);
    if (!lowerResult.has_value()) {
        std::cerr << lowerResult.error().ToString() << "\n";
        return false;
    }
    return true;
}

std::shared_ptr<std::istream> OpenInputFile(const std::string& filename) {
    std::ifstream file;
    if (filename != "-") {
        file.open(filename);
        if (!file.is_open()) {
            return nullptr;
        }
    }
    std::istream& in = filename == "-" ? std::cin : file;
    std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    SignErrorsIfMarked(source, "Qumir " QUMIR_VERSION_STRING ", https://github.com/resetius/qumir");
    return std::make_shared<std::istringstream>(std::move(source));
}

std::shared_ptr<std::ostream> OpenOutputFile(const std::string& filename, bool randomAccess = false) {
    if (filename == "-") {
        if (!randomAccess) {
            return std::make_shared<std::ostream>(std::cout.rdbuf());
        } else {
            std::shared_ptr<std::ostream> stream;
            stream.reset(new std::ostringstream(), [](std::ostream* os) {
                auto sstr = static_cast<std::ostringstream*>(os);
                std::cout << sstr->str();
                delete sstr;
            });
            return stream;
        }
    } else {
        auto fileStream = std::make_shared<std::ofstream>(filename, std::ios::binary);
        if (!fileStream->is_open()) {
            return nullptr;
        }
        return fileStream;
    }
}

int GenerateAst(const std::string& inputFile, const std::string& outputFile, bool transformed, bool coreInput, bool verbose, const TModuleConfig& moduleConfig, int targetBits) {
    if (verbose) {
        std::cerr << "Generating " << (transformed ? "transformed " : "") << "AST from " << inputFile << " to " << outputFile << "\n";
    }

    auto in = OpenInputFile(inputFile);
    if (!in) {
        std::cerr << "Failed to open input file: " << inputFile << "\n";
        return 1;
    }

    NFrontend::TFrontend frontend(FrontendOptions(inputFile, coreInput, moduleConfig));
    auto modules = SetupModules(frontend.GetResolver(), coreInput);

    auto expected = frontend.Parse(*in);
    if (!expected.has_value()) {
        std::cerr << expected.error().ToString() << std::endl;
        return 1;
    }
    auto ast = std::move(expected.value());
    if (transformed) {
        ConfigureTarget(frontend.GetModule(), targetBits);
        auto error = frontend.Transform(ast);
        if (!error) {
            std::cerr << error.error().ToString() << "\n";
            return 1;
        }
    }

    auto out = OpenOutputFile(outputFile);
    if (!out) {
        std::cerr << "Failed to open output file: " << outputFile << "\n";
        return 1;
    }

    if (transformed) {
        NFrontend::PrintTransformedAst(*out, ast, frontend.GetResolver(), QUMIR_COMMIT);
    } else {
        *out << ast;
    }
    return 0;
}

int GenerateIr(const std::string& inputFile, const std::string& outputFile, int optLevel, bool coreInput, bool verbose, const TModuleConfig& moduleConfig, NIR::TDebugOptions debugOptions, int targetBits) {
    if (verbose) {
        std::cerr << "Generating IR from " << inputFile << " to " << outputFile << "\n";
    }

    auto in = OpenInputFile(inputFile);
    if (!in) {
        std::cerr << "Failed to open input file: " << inputFile << "\n";
        return 1;
    }

    NFrontend::TFrontend frontend(FrontendOptions(inputFile, coreInput, moduleConfig, debugOptions));
    auto modules = SetupModules(frontend.GetResolver(), coreInput);
    if (!LowerInput(frontend, *in, targetBits)) {
        return 1;
    }
    auto& module = frontend.GetModule();
    if (optLevel > 0) {
        frontend.Optimize();
    }

    auto out = OpenOutputFile(outputFile);
    if (!out) {
        std::cerr << "Failed to open output file: " << outputFile << "\n";
        return 1;
    }

    module.Print(*out);
    return 0;
}

// --export lists every external symbol of the object: `used` definitions, which
// kernel modules keep external for wasm-ld libcalls such as __multi3, become internal too.
// A name the module does not define is an error, not an object without it.
bool ExportOnly(NIR::TModule& module, const std::unordered_set<std::string>& exports) {
    auto missing = exports;
    for (auto& function : module.Functions) {
        function.Used = false;
        missing.erase(function.Name);
    }
    for (const auto& name : missing) {
        std::cerr << "--export: no function " << name << " in the module\n";
    }
    return missing.empty();
}

// LLVM mishandles an unprefixed feature name (crash in the MC layer).
bool IsFeatureList(const std::string& list) {
    size_t begin = 0;
    while (true) {
        const size_t end = list.find(',', begin);
        const size_t length = (end == std::string::npos ? list.size() : end) - begin;
        if (length < 2 || (list[begin] != '+' && list[begin] != '-')) {
            return false;
        }
        if (end == std::string::npos) {
            return true;
        }
        begin = end + 1;
    }
}

int GenerateLlvm(const std::string& inputFile, const std::string& outputFile, int optLevel, bool coreInput, bool verbose, const TModuleConfig& moduleConfig, NIR::TDebugOptions debugOptions, int targetBits, const std::string& targetFeatures, const std::unordered_set<std::string>& exports) {
    if (verbose) {
        std::cerr << "Generating LLVM IR from " << inputFile << " to " << outputFile << "\n";
    }

    auto in = OpenInputFile(inputFile);
    if (!in) {
        std::cerr << "Failed to open input file: " << inputFile << "\n";
        return 1;
    }

    NFrontend::TFrontend frontend(FrontendOptions(inputFile, coreInput, moduleConfig, debugOptions));
    auto modules = SetupModules(frontend.GetResolver(), coreInput);
    if (!LowerInput(frontend, *in, targetBits)) {
        return 1;
    }
    auto& module = frontend.GetModule();

    NCodeGen::TLLVMCodeGenOptions cgOptions{
        .TargetFeatures = targetFeatures,
    };
    if (!exports.empty()) {
        if (!ExportOnly(module, exports)) {
            return 1;
        }
        cgOptions.Exports = &exports;
    }
    if (targetBits != 0) {
        cgOptions.TargetTriple = targetBits == 32
            ? "wasm32-unknown-unknown"
            : "wasm64-unknown-unknown";
    }
    NCodeGen::TLLVMCodeGen cg(cgOptions);
    std::unique_ptr<NCodeGen::ILLVMModuleArtifacts> artifacts;
    try {
        artifacts = cg.Emit(module, optLevel);
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
    if (!artifacts) {
        std::cerr << "Codegen error " << "\n";
        return 1;
    }

    auto out = OpenOutputFile(outputFile);
    if (!out) {
        std::cerr << "Failed to open output file: " << outputFile << "\n";
        return 1;
    }

    artifacts->PrintModule(*out);
    return 0;
}

#if 0
struct TSpawner {
    TSpawner(std::string command, std::vector<const char*> args)
        : Command(std::move(command))
        , Args(std::move(args))
    {
    }

    void Run() {
        std::cerr << "Spawning process: " << Command;
        for (const auto& arg : Args) {
            std::cerr << " " << arg;
        }
        std::cerr << "\n";

        if (pipe(Pipefd) == -1) {
            throw std::runtime_error("pipe() failed");
        }

        Pid = fork();
        if (Pid == -1) {
            throw std::runtime_error("fork() failed");
        }

        if (Pid == 0) {
            // Child process
            close(Pipefd[0]); // Close read end
            dup2(Pipefd[1], STDOUT_FILENO); // Redirect stdout to pipe
            close(Pipefd[1]); // Close original write end

            std::vector<char*> execArgs;
            execArgs.push_back(const_cast<char*>(Command.c_str()));
            for (const auto& arg : Args) {
                execArgs.push_back(const_cast<char*>(arg));
            }
            execArgs.push_back(nullptr);

            execvp(Command.c_str(), execArgs.data());
            // If execvp returns, an error occurred
            std::cerr << "execvp() failed\n";
            exit(1);
        } else {
            // Parent process
            close(Pipefd[1]); // Close write end
        }
    }

    void Wait() {
        int status;
        waitpid(Pid, &status, 0);
        if (WIFEXITED(status)) {
            int exitStatus = WEXITSTATUS(status);
            if (exitStatus != 0) {
                throw std::runtime_error("Child process exited with status " + std::to_string(exitStatus));
            }
        } else {
            throw std::runtime_error("Child process did not terminate normally");
        }
    }

    int GetReadFd() const {
        return Pipefd[0];
    }

    int GetWriteFd() const {
        return Pipefd[1];
    }

    std::string Command;
    std::vector<const char*> Args;
    int Pipefd[2];
    int Pid;
};

void GenerateObjFromAsm(const std::string& asmCode, std::ostream& objOut) {
    TSpawner spawner("/usr/bin/as", {"as", "-o", "/dev/stdout", "-", nullptr});

    spawner.Run();

    auto reader = std::jthread([&]() {
        char buffer[4096];
        ssize_t bytesRead;
        while ((bytesRead = read(spawner.GetReadFd(), buffer, sizeof(buffer))) > 0) {
            objOut.write(buffer, bytesRead);
        }
        close(spawner.GetReadFd());
    });

    auto writer = std::jthread([&]() {
        ssize_t totalWritten = 0;
        ssize_t toWrite = asmCode.size();
        const char* data = asmCode.data();
        while (totalWritten < toWrite) {
            ssize_t written = write(spawner.GetWriteFd(), data + totalWritten, toWrite - totalWritten);
            if (written == -1) {
                if (errno == EINTR) continue; // Retry on interrupt
                std::cerr << "write() failed\n";
                break;
            }
            totalWritten += written;
        }
        close(spawner.GetWriteFd());
    });

    reader.join();
    writer.join();

    spawner.Wait();
}
#endif

// A null backend means the LLVM one.
int Generate(const std::string& inputFile, const std::string& outputFile, bool compileOnly, bool generateAsm, int optLevel, int wasmBits, const std::string& targetFeatures, bool coreInput, bool verbose, const TModuleConfig& moduleConfig, NIR::TDebugOptions debugOptions, std::unique_ptr<NCodeGen::ICodegenBackend> backend, const std::unordered_set<std::string>& exports) {
    if (verbose) {
        std::cerr << "Compiling " << inputFile << " to " << outputFile << "\n";
    }

    auto in = OpenInputFile(inputFile);
    if (!in) {
        std::cerr << "Failed to open input file: " << inputFile << "\n";
        return 1;
    }

    NFrontend::TFrontend frontend(FrontendOptions(inputFile, coreInput, moduleConfig, debugOptions));
    auto modules = SetupModules(frontend.GetResolver(), coreInput);
    if (!LowerInput(frontend, *in, wasmBits)) {
        return 1;
    }
    auto& module = frontend.GetModule();
    const bool hasCoroutines = std::any_of(module.Functions.begin(), module.Functions.end(),
        [](const NIR::TFunction& function) { return function.IsCoroutine; });
    // coro-split requires at least O1; bump automatically when coroutines are present
    const int effectiveOptLevel = (hasCoroutines && optLevel == 0) ? 1 : optLevel;

    if (effectiveOptLevel > 0 && !debugOptions.EmitDebugPoints) {
        frontend.Optimize();
    }

    NCodeGen::TLLVMBackendOptions backendOptions{
        .TargetFeatures = targetFeatures,
        .OptLevel = effectiveOptLevel,
    };
    if (!exports.empty()) {
        if (!ExportOnly(module, exports)) {
            return 1;
        }
        backendOptions.Exports = &exports;
    }
    if (wasmBits == 32) {
        backendOptions.TargetTriple = "wasm32-unknown-unknown";
    } else if (wasmBits == 64) {
        backendOptions.TargetTriple = "wasm64-unknown-unknown";
    }
    if (!backend) {
        backend = std::make_unique<NCodeGen::TLLVMBackend>(backendOptions);
    }
    auto code = generateAsm
        ? backend->EmitAsm(module)
        : backend->EmitObject(module, NCodeGen::EObjectUse::Link);
    if (!code) {
        std::cerr << code.error().ToString() << "\n";
        return 1;
    }

    // Special path: when targeting wasm and linking, produce a final .wasm via wasm-ld
    if (wasmBits != 0 && !generateAsm && !compileOnly) {
        const std::string objTmp = outputFile + ".tmp.o";
        {
            std::ofstream objFile(objTmp, std::ios::binary);
            if (!objFile) {
                std::cerr << "Failed to open temp object file: " << objTmp << "\n";
                return 1;
            }
            objFile.write(code->data(), static_cast<std::streamsize>(code->size()));
        }
        std::string cmd = std::string("wasm-ld --no-entry --export-all --allow-undefined ")
            + (wasmBits == 64 ? "-mwasm64 " : "") + "-o " + outputFile + " " + objTmp;
        int rc = std::system(cmd.c_str());
        std::remove(objTmp.c_str());
        if (rc != 0) {
            std::cerr << "wasm-ld failed with code " << rc << "\n";
            return 1;
        }
        return 0;
    }

    auto outFile = OpenOutputFile(outputFile, /*randomAccess*/ !generateAsm);
    if (!outFile) {
        std::cerr << "Failed to open output file: " << outputFile << "\n";
        return 1;
    }
    if (compileOnly) {
        outFile->write(code->data(), static_cast<std::streamsize>(code->size()));
        outFile->flush();
    } else {
        NCodeGen::LinkExecutable(*code, *outFile);
    }
    return 0;
}

std::string OutputFilename(const std::string& inputFile, const std::string& newExt) {
    auto dotPos = inputFile.rfind('.');
    if (dotPos != std::string::npos) {
        return inputFile.substr(0, dotPos) + newExt;
    } else {
        return inputFile + newExt;
    }
}

} // namespace {

// Compiler driver (stub)
int main(int argc, char** argv) {
    NCodeGen::TLLVMInitializer llvmInit;

    bool compileOnly = false;
    std::string outputFile;
    std::string inputFile;
    bool generateAst = false;
    bool generateTransformedAst = false;
    bool generateIr = false;
    bool generateLlvm = false;
    bool generateAsm = false;
    int optLevel = 0;
    int wasmBits = 0; // 0 = native, 32, 64
    std::string targetFeatures;
    bool coreInput = false;
    bool verbose = false;
#ifdef QUMIR_ENABLE_TPDE
    bool useTpde = false;
#endif
    NIR::TDebugOptions debugOptions;
    TModuleConfig moduleConfig;
    std::unordered_set<std::string> exports;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-c")) {
            compileOnly = true;
        } else if (!std::strcmp(argv[i], "-g")) {
            debugOptions.EmitDebugInfo = true;
        } else if (!std::strcmp(argv[i], "--debug-points")) {
            debugOptions.EmitDebugPoints = true;
        } else if (!std::strcmp(argv[i], "-o")) {
            if (i + 1 < argc) {
                outputFile = argv[++i];
            } else {
                std::cerr << "-o requires an argument\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            std::cout << "qumirc [options] <input file>\n"
                         "Options:\n"
                         "  -c            Compile only, do not link\n"
                         "  -g            Collect debug info (O0 only)\n"
                         "  --debug-points Emit browser debug points (O0 only)\n"
                         "  -o <file>     Write output to <file> (default: " << (compileOnly ? "N/A" : A_OUT) << ")\n"
                         "  --ast         Generate parsed AST only (no IR, no codegen)\n"
                         "  --transformed-ast Generate transformed AST only (no IR, no codegen)\n"
                         "  --ir          Generate IR only (no codegen)\n"
                         "  --llvm        Generate LLVM IR only (no object code)\n"
                         "  --wasm        Target WebAssembly, 32-bit (alias for --wasm32)\n"
                         "  --wasm32      Target wasm32-unknown-unknown\n"
                         "  --wasm64      Target wasm64-unknown-unknown\n"
                         "  --target-features <list>  LLVM target features, e.g. +simd128\n"
#ifdef QUMIR_ENABLE_TPDE
                         "  --tpde        Compile with the TPDE backend instead of LLVM\n"
#endif
                         "  --core        Parse input as core language\n"
                         "  --module-path <dir>  Add a search directory for .oz modules (repeatable)\n"
                         "  --module <file.oz>   Register an explicit .oz module (repeatable)\n"
                         "  --export <name>      Keep only the named functions external in an object (repeatable)\n"
                         "  -S            Generate assembly only (no linking), implies -c\n"
                         "  -O <level>    Optimization level (0-3), default 0\n"
                         "  -O0           Optimization level 0 (no optimizations)\n"
                         "  -O1           Optimization level 1\n"
                         "  -O2           Optimization level 2\n"
                         "  -O3           Optimization level 3\n"
                         "  --verbose     Enable verbose output\n"
                         "  --version, -v Show version information\n"
                         "  --help, -h    Show this help message\n";
            return 0;
        } else if (!std::strcmp(argv[i], "--version") || !std::strcmp(argv[i], "-v")) {
            std::cout << QUMIR_VERSION_STRING << "\n";
            return 0;
        } else if (!std::strcmp(argv[i], "--ast")) {
            generateAst = true;
        } else if (!std::strcmp(argv[i], "--transformed-ast")) {
            generateTransformedAst = true;
        } else if (!std::strcmp(argv[i], "--ir")) {
            generateIr = true;
        } else if (!std::strcmp(argv[i], "--llvm")) {
            generateLlvm = true;
        } else if (!std::strcmp(argv[i], "--wasm") || !std::strcmp(argv[i], "--wasm32")) {
            wasmBits = 32;
        } else if (!std::strcmp(argv[i], "--wasm64")) {
            wasmBits = 64;
        } else if (!std::strcmp(argv[i], "--target-features")) {
            if (i + 1 < argc) {
                targetFeatures = argv[++i];
                if (!IsFeatureList(targetFeatures)) {
                    std::cerr << "--target-features: expected a comma separated list of +feature/-feature\n";
                    return 1;
                }
            } else {
                std::cerr << "--target-features requires an argument\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "-S")) {
            generateAsm = true;
            compileOnly = true;
        } else if (!std::strcmp(argv[i], "-O")) {
            if (i + 1 < argc) {
                optLevel = std::atoi(argv[++i]);
                if (optLevel < 0 || optLevel > 3) {
                    std::cerr << "Optimization level must be between 0 and 3\n";
                    return 1;
                }
            } else {
                std::cerr << "-O requires an argument\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "-O0")) {
            optLevel = 0;
        } else if (!std::strcmp(argv[i], "-O1")) {
            optLevel = 1;
        } else if (!std::strcmp(argv[i], "-O2")) {
            optLevel = 2;
        } else if (!std::strcmp(argv[i], "-O3")) {
            optLevel = 3;
        } else if (!std::strcmp(argv[i], "--core")) {
            coreInput = true;
        } else if (!std::strcmp(argv[i], "--module-path")) {
            if (i + 1 < argc) {
                moduleConfig.Paths.push_back(argv[++i]);
            } else {
                std::cerr << "--module-path requires a directory argument\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "--module")) {
            if (i + 1 < argc) {
                moduleConfig.Files.push_back(argv[++i]);
            } else {
                std::cerr << "--module requires a file argument\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "--export")) {
            if (i + 1 < argc) {
                exports.insert(argv[++i]);
            } else {
                std::cerr << "--export requires a function name\n";
                return 1;
            }
        } else if (!std::strcmp(argv[i], "--verbose")) {
            verbose = true;
#ifdef QUMIR_ENABLE_TPDE
        } else if (!std::strcmp(argv[i], "--tpde")) {
            useTpde = true;
#endif
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            std::cerr << "Unknown option: " << argv[i] << "\n";
            return 1;
        } else {
            inputFile = argv[i];
        }
    }
    if (inputFile.empty()) {
        std::cerr << "No input file\n";
        return 1;
    }

    std::unique_ptr<NCodeGen::ICodegenBackend> backend;
#ifdef QUMIR_ENABLE_TPDE
    if (useTpde) {
        if (generateAsm || generateLlvm || wasmBits != 0 || !targetFeatures.empty()) {
            std::cerr << "--tpde: no assembly, LLVM IR, wasm output or target features, -S, --llvm, --wasm and --target-features need the LLVM backend\n";
            return 1;
        }
        backend = std::make_unique<NCodeGen::TTpdeBackend>();
    }
#endif
    if (!exports.empty() && (backend || !(compileOnly || generateLlvm))) {
        std::cerr << "--export: LLVM objects only (-c, -S or --llvm)\n";
        return 1;
    }

    debugOptions.EmitDebugInfo = debugOptions.EmitDebugInfo && optLevel == 0;
    if (debugOptions.EmitDebugPoints && (optLevel != 0 || (!generateIr && !generateLlvm && wasmBits != 32))) {
        std::cerr << "--debug-points requires O0 and wasm32, --ir or --llvm\n";
        return 1;
    }

    // The directory of the main source file is searched before explicit paths.
    {
        auto dir = std::filesystem::path(inputFile).parent_path();
        moduleConfig.Paths.insert(moduleConfig.Paths.begin(), dir.empty() ? "." : dir.string());
    }

    moduleConfig.IncludeDebugRuntime = debugOptions.EmitDebugPoints;
    if (generateAst || generateTransformedAst) {
        if (outputFile.empty()) {
            outputFile = OutputFilename(inputFile, ".ast");
        }
        return GenerateAst(inputFile, outputFile, generateTransformedAst, coreInput, verbose, moduleConfig, wasmBits);
    }

    if (generateIr) {
        if (outputFile.empty()) {
            outputFile = OutputFilename(inputFile, ".ir");
        }
        return GenerateIr(inputFile, outputFile, optLevel, coreInput, verbose, moduleConfig, debugOptions, wasmBits);
    }

    if (generateLlvm) {
        if (outputFile.empty()) {
            outputFile = OutputFilename(inputFile, ".ll");
        }
        return GenerateLlvm(inputFile, outputFile, optLevel, coreInput, verbose, moduleConfig, debugOptions, wasmBits, targetFeatures, exports);
    }

    if (!compileOnly && outputFile.empty()) {
        outputFile = wasmBits != 0 ? OutputFilename(inputFile, ".wasm") : A_OUT;
    }

    std::string finalOutput = outputFile;
    if (finalOutput.empty()) {
        finalOutput = compileOnly
            ? (generateAsm
                ? OutputFilename(inputFile, ".s")
                : OutputFilename(inputFile, ".o"))
            : outputFile;
    }

    return Generate(inputFile, finalOutput, compileOnly, generateAsm, optLevel, wasmBits, targetFeatures, coreInput, verbose, moduleConfig, debugOptions, std::move(backend), exports);
}
