#include "parser.h"
#include "cppstate.h"

#include "parsing/syntax.h"
#include "tools/commandline.h"
#include "tools/tools.h"

#include "processing/configuration.h"
#include "project/command.h"
#include "project/project.h"
#include "project/targetid.h"

#include <logger/log.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
constexpr auto Dot = ".";

bool isWindowsOnlyHeader(const std::filesystem::path &path)
{
#if defined(_WIN32)
    (void)path;
    return false;
#else
    const auto stem = path.stem().string();
    return stem.ends_with("_win") || stem.ends_with("_win32");
#endif
}
}

Parser::Parser(const std::filesystem::path &inputPath, const bool isQuickMode,
               const ArgumentsList &arguments, std::shared_ptr<Project> project)
    : _arguments(arguments), _project(project), _isQuickMode(isQuickMode)
{
    auto input = inputPath;

    if (input.empty())
    {
        input = std::filesystem::current_path();
    }

    if (not std::filesystem::exists(input))
    {
        Log::error("Input path does not exist, cannot continue:", input);
        _status = AppError::WrongInputPath;
        return;
    }

    input = std::filesystem::absolute(input).lexically_normal();

    const auto dir = std::filesystem::directory_entry(input);

    if (dir.is_regular_file())
    {
        Log::information("Got a regular file ", input);
        _paths.projectEntryPoint = dir;
        const auto base = std::filesystem::path(input).remove_filename();
        _paths.projectDirectory = std::filesystem::directory_entry(base);

        const auto type = fileType(input);

        if (type == Syntax::FileType::Project)
        {
            _paths.projectFile = dir;
            _paths.projectEntryPoint.clear();
        }
        else if (type == Syntax::FileType::Cpp || type == Syntax::FileType::C ||
                 type == Syntax::FileType::Assembly)
        {
            _paths.projectEntryPoint = dir;
        }
        else
        {
            Log::error(
                "Input file type is incorrect: neither .gibs, nor a C/C++ source file:",
                input, "Extension is:", input.extension());
            _status = AppError::IncorrectInputFileType;
            return;
        }
    }
    else if (dir.is_directory())
    {
        Log::information("Got a directory, will scan it for project files or main.cpp:",
                         input);
        _paths.projectDirectory = dir;

        scanProjectDirectoryForEntryPoints();
    }

    _paths.workingDirectory = _paths.projectDirectory;

    addIncludePath(_paths.projectDirectory);

    std::error_code buildDirectoryError;
    std::filesystem::create_directories(_paths.buildDirectory, buildDirectoryError);
    if (buildDirectoryError)
    {
        Log::error("Could not create build directory:", _paths.buildDirectory);
        _status = AppError::ConfigurationError;
    }

    _project->setBuildDirectory(_paths.buildDirectory);
}

AppError Parser::status() const
{
    return _status;
}

void Parser::parse()
{
    // Take project name from parent directory - for now. It can be adjusted later if
    // "target name" command is found inside project files
    _project->id = TargetId(_paths.projectDirectory.parent_path().filename().string(),
                            TargetId::Type::Executable);
    _project->id.setRootDirectory(_paths.projectDirectory);

    Log::information("Project name:", _project->id.name());

    if (_paths.projectFile.has_filename())
    {
        parseProjectFile(_paths.projectFile, _project->id);
    }

    if (_paths.projectEntryPoint.has_filename())
    {
        Command link;
        link.targetId = _project->id;
        // TODO: executable or library or just target - decide
        link.type = Syntax::Command::Executable;
        link.append(_project->id.name());
        link.finalize(_arguments, _paths);
        _project->addCommand(link);
        parseCppFile(_paths.projectEntryPoint, _project->id);
    }

    if (_project->compileTests())
    {
        parseTestDirectories();
    }

    if (_status == AppError::NoError)
    {
        _project->onParsingFinished();
    }
}

bool Parser::scanProjectDirectoryForEntryPoints()
{
    const auto &dir = _paths.projectDirectory;

    for (auto const &it : std::filesystem::directory_iterator(dir))
    {
        const auto type = fileType(it.path());

        if (type == Syntax::FileType::Project)
        {
            _paths.projectFile = it.path();
        }
        else if (type == Syntax::FileType::Cpp)
        {
            if (it.path().stem() == Syntax::Extension::Main)
            {
                _paths.projectEntryPoint = it.path();
                break;
            }
        }
    }

    if (std::filesystem::directory_entry(_paths.projectFile).exists() or
        std::filesystem::directory_entry(_paths.projectEntryPoint).exists())
    {
        return true;
    }

    Log::error("Neither .gibs, nor a C++ source file has been found in directory:",
               _paths.projectDirectory);

    _status = AppError::EntryPointNotFound;
    return false;
}

std::string Parser::absoluteCommandModifierPath(const Command &command,
                                                const std::string &modifier) const
{
    if (command.type == Syntax::Command::Tests &&
        command.value() == Syntax::Modifier::Directory)
    {
        return _paths.absolutePath(modifier).string();
    }

    if (command.type == Syntax::Command::Source)
    {
        const auto path = std::filesystem::path(modifier);
        if (path.is_absolute())
        {
            return path.string();
        }

        return _paths.absolutePath(path).string();
    }

    if (command.type == Syntax::Command::Include and
        modifier != Syntax::Modifier::Library)
    {
        const auto cleaned = Tools::prepareIncludePath(modifier);
        return _paths.absolutePath(cleaned).string();
    }

    return modifier;
}

void Parser::parseProjectFile(const std::filesystem::path &path, const TargetId &id)
{
    std::ifstream file(path, std::iostream::in);

    if (file.is_open() == false)
    {
        Log::error("Could not open file for reading:", path);
        return;
    }

    Log::debug("Reading project file:", path);

    CppState state;
    state.id = id;

    std::string line;
    // TODO: implement a custom file reading routine to read it character by character and
    // parse on the fly
    while (std::getline(file, line))
    {
        Log::verbose("Read:", path.filename(), ":", line);
        parseProjectLine(std::move(line), &state);
    }

    file.close();
}

void Parser::parseCppFile(const std::filesystem::path &path, const TargetId &id)
{
    const auto absolutePath =
        path.is_absolute() ? path : (_paths.workingDirectory / path).lexically_normal();

    if (Tools::contains(_compiledFiles, absolutePath.string()))
    {
        if (fileType(absolutePath) == Syntax::FileType::H)
        {
            if (const auto source = findCppFile(absolutePath.string());
                source.has_value())
            {
                linkExistingProjectSource(
                    id, (workingDirectory() / source.value()).lexically_normal());
            }
        }
        else
        {
            linkExistingProjectSource(id, absolutePath);
        }
        Log::verbose("Skipping, already parsed:", absolutePath);
        return;
    }

    addIncludePath(absolutePath);

    std::ifstream file(absolutePath, std::iostream::in);

    if (not file.is_open())
    {
        Log::error("Could not open file for reading:", absolutePath);
        return;
    }

    Log::debug("Reading file:", absolutePath);
    _compiledFiles.emplace_back(absolutePath.string());

    CppState state;
    state.id = id;
    state.currentFile = path.is_absolute() ? path : workingDirectory() / path;

    std::string line;

    // TODO: implement a custom file reading routine to read it character by character and
    // parse on the fly
    while (std::getline(file, line))
    {
        Log::verbose("Read:", absolutePath.filename(), ":", line);
        parseCppLine(std::move(line), &state);

        if (state.shouldFinish)
        {
            break;
        }
    }

    file.close();

    const auto type = fileType(absolutePath);

    if (type == Syntax::FileType::Cpp || type == Syntax::FileType::C ||
        type == Syntax::FileType::Assembly)
    {
        // Prepare link command if not already present:
        auto linkId = _project->linkCommandIdFor(state.id, state.currentFile);
        if (linkId == 0) [[unlikely]]
        {
            Command link;
            link.type = state.id.type() == TargetId::Type::Executable
                            ? Syntax::Command::Executable
                            : Syntax::Command::Library;
            link.targetId = id;
            link.append(std::filesystem::relative(state.id.name(), root()).string());
            link.finalize(_arguments, _paths);
            linkId = link.id();
            _project->addCommand(link);
        }

        auto linkCommand = &_project->commandRef(linkId);

        // Now, add compilation command for this cpp file:
        Command compile;
        compile.type = Syntax::Command::Source;
        {
            compile.append(absolutePath.string());
        }
        compile.targetId = state.id;
        compile.parentId = linkCommand->id();
        compile.finalize(_arguments, _paths);
        compile.objectReference().includePaths.emplace_back(
            _paths.workingDirectory.lexically_normal().string());
        for (const auto &includePath : _paths.includePaths)
        {
            compile.objectReference().inferredIncludePaths.emplace_back(
                (_paths.workingDirectory / includePath).lexically_normal().string());
        }
        compile.objectReference().defines = linkCommand->object().defines;

        Log::debug("Adding object file to linker command:", compile.object().name);

        linkCommand->addLinkObject(compile.object().name);

        Log::information("Compiling cpp file:", absolutePath.filename());
        _project->addCommand(compile);
    }
    else if (type == Syntax::FileType::H)
    {
        if (isWindowsOnlyHeader(absolutePath))
        {
            Log::verbose("Skipping Windows-only header:", absolutePath);
            return;
        }

        Log::debug("Looking for a source file accompanying this header:",
                   absolutePath.filename());
        // TODO: handle case where source file is in a different directory... maybe cache
        // the dir structure ?
        // }
        const auto cppPathOptional = findCppFile(absolutePath.string());

        if (cppPathOptional.has_value()) [[likely]]
        {
            const auto &cppPath = cppPathOptional.value();
            if (fileType(cppPath) == Syntax::FileType::Cpp)
            {
                // If a library target already exists for the folder containing this
                // cpp file, prefer parsing under that library target so object files
                // are assigned correctly. This handles headers that are included
                // from other targets but actually belong to a library.
                Log::information("Parsing cpp file for header:", path.filename(),
                                 "under target ID:", state.id);

                // Determine absolute path of the cpp file
                const auto cppAbs = (workingDirectory() / cppPath).lexically_normal();

                if (_isParsingTestProject && linkExistingProjectSource(state.id, cppAbs))
                {
                    return;
                }

                // Look for an existing library command whose target root directory
                // is a parent of this cpp file. If found, parse under that target.
                TargetId parseId = state.id;
                for (const auto &cmd : _project->commands)
                {
                    if (cmd.type == Syntax::Command::Library &&
                        not cmd.targetId.rootDirectory().empty())
                    {
                        const auto libRoot =
                            cmd.targetId.rootDirectory().lexically_normal();
                        // If cppAbs is inside libRoot, use library's target id
                        const auto relative = cppAbs.lexically_relative(libRoot);
                        if (!relative.empty())
                        {
                            const auto first = *relative.begin();
                            if (first != ".." && first != ".")
                            {
                                parseId = cmd.targetId;
                                Log::verbose("Detected existing library target for cpp:",
                                             cppPath, "using target:", parseId);
                                break;
                            }
                        }
                    }
                }

                parseCppFile(cppPath, parseId);
            }
        }
        else [[unlikely]]
        {
            Log::information("Cpp file not found for header:", path.filename());
        }
    }
}

bool Parser::linkExistingProjectSource(const TargetId &targetId,
                                       const std::filesystem::path &sourcePath)
{
    const auto source = std::find_if(
        _project->commands.begin(), _project->commands.end(),
        [&sourcePath](const Command &current)
        {
            return current.type == Syntax::Command::Source &&
                   current.object().sourcePath.lexically_normal() == sourcePath;
        });
    if (source == _project->commands.end())
    {
        return false;
    }

    // TODO: use caching, hash maps to speed things up
    const auto targetLinkId = _project->linkCommandIdFor(targetId, sourcePath);
    if (targetLinkId == NullCommandId)
    {
        return false;
    }
    auto &testTarget = _project->commandRef(targetLinkId);
    if (testTarget.type == Syntax::Command::Library)
    {
        return true;
    }
    const auto addUniqueLink = [&testTarget](const std::string &path)
    {
        const auto &executable = testTarget.executable();
        if (std::find(executable.objects.begin(), executable.objects.end(), path) ==
                executable.objects.end() &&
            std::find(executable.libraries.begin(), executable.libraries.end(), path) ==
                executable.libraries.end())
        {
            testTarget.addLinkObject(path);
        }
    };

    if (source->parentId == NullCommandId)
    {
        addUniqueLink(source->object().name);
        return true;
    }

    const auto &owner = _project->commandRef(source->parentId);
    if (owner.type == Syntax::Command::Library)
    {
        addUniqueLink(owner.object().name);
    }
    else if (owner.type == Syntax::Command::Executable)
    {
        for (const auto &object : owner.executable().objects)
        {
            const auto ownedSource =
                std::find_if(_project->commands.begin(), _project->commands.end(),
                             [&object](const Command &current)
                             {
                                 return current.type == Syntax::Command::Source &&
                                        current.object().name == object;
                             });
            if (ownedSource != _project->commands.end() &&
                ownedSource->object().sourcePath.stem().string() != "main")
            {
                addUniqueLink(object);
            }
        }
        for (const auto &library : owner.executable().libraries)
        {
            addUniqueLink(library);
        }
    }

    return true;
}

void Parser::parseProjectLine(std::string &&line, CppState *state)
{
    assert(state);

    if (line.size() == 0)
    {
        return;
    }

    if (line.at(0) == Syntax::Comment::Project)
    {
        Log::debug("Found a comment, ignoring...");
        return;
    }

    std::string word;
    Command command;
    bool inQuotes = false;

    for (const auto &character : std::as_const(line))
    {
        if (character == '"')
        {
            inQuotes = not inQuotes;
        }
        else if (Tools::isWhitespace(character) and not inQuotes)
        {
            if (word.empty() == true)
            {
                // Skip indentation and long whitespace
                continue;
            }

            // Make sure word gets cleaned up even if we exit early
            const auto guard = Tools::ScopeGuard([&word] { word.clear(); });

            if (word.size() == 1 and word.at(0) == Syntax::Comment::Project) [[unlikely]]
            {
                // Skip comment line
                continue;
            }

            word = absoluteCommandModifierPath(command, std::move(word));
            command.append(word);
        }
        else
        {
            word.push_back(character);
        }
    }

    if (inQuotes)
    {
        Log::error("Unterminated quoted value in project file:", line);
        _status = AppError::ConfigurationError;
        return;
    }

    if (not word.empty())
    {
        word = absoluteCommandModifierPath(command, std::move(word));
        command.append(word);
    }

    command.finalize(_arguments, _paths);

    if (command.type == Syntax::Command::Unknown)
    {
        return;
    }

    if (not command.isValid())
    {
        _status = AppError::InvalidProjectCommand;
        return;
    }

    handleCommand(command, state);
}

void Parser::parseCppLine(std::string &&line, CppState *state)
{
    // TODO: move command parsing to a separate class. Keep this class only
    // for orchestrating the parsing of files and handling of commands, but
    // not for the actual parsing of text into commands
    assert(state);

    if (line.size() == 0)
    {
        return;
    }

    std::string word;
    Command command;
    bool isOneLineCommand = false;
    bool isCppInclude = false;
    bool inQuotes = false;

    enum class Action
    {
        Continue,
        Break
    };

    const auto processWord = [&](std::string &word, auto &state) -> Action
    {
        // Make sure word gets cleaned up even if we exit early
        const auto guard = Tools::ScopeGuard([&word] { word.clear(); });

        if (word == Syntax::Comment::MultilineEnd) [[unlikely]]
        {
            state->isCommentBlock = false;
            state->isProjectCommentBlock = false;
            return Action::Continue;
        }

        // TODO: when a comment begins mid-line, finish existing Command

        // TODO: update TargetId properly!

        // Recognize project comments and comment blocks:
        if (word == Syntax::Comment::MultilineBeginProject)
        {
            state->isProjectCommentBlock = true;
            return Action::Continue;
        }
        else if (word == Syntax::Comment::OneLine)
        {
            return Action::Continue;
        }
        else if (word == Syntax::Comment::MultilineBegin) [[unlikely]]
        {
            // Recognize C++ comments and comment blocks:
            state->isCommentBlock = true;
            return Action::Continue;
        }

        if (state->isCommentBlock)
        {
            // Skip C++ comments
            return Action::Continue;
        }

        if (word == Syntax::CppKeywords::Include)
        {
            isOneLineCommand = true;
            isCppInclude = true;
            command.type = Syntax::Command::Include;
            return Action::Continue;
        }

        if (word == Syntax::Comment::OneLineProject)
        {
            isOneLineCommand = true;
            return Action::Continue;
        }

        // TODO: add code to check if first word was not recognized - then we can skip the
        // line?

        // Processing of comment meta data is done. Now we can proceed with parsing other
        // parts of text:

        // Handle commands in comments:
        if (isOneLineCommand or state->isProjectCommentBlock
            // TODO: c++20 modules
        )
        {
            if (command.type == Syntax::Command::Include &&
                (word.starts_with("-l") || word.starts_with("-L")))
            {
                command.append(word);
                return Action::Continue;
            }
            if (command.type == Syntax::Command::Include && !isCppInclude &&
                !state->currentFile.empty())
            {
                const auto includePath = Tools::prepareIncludePath(word);
                const auto projectPath = _paths.projectDirectory / includePath;
                if (std::filesystem::exists(projectPath))
                {
                    word = projectPath.lexically_normal().string();
                }
                else
                {
                    word = (state->currentFile.parent_path() / includePath)
                               .lexically_normal()
                               .string();
                }
            }
            else if (command.type == Syntax::Command::Include && isCppInclude &&
                     !state->currentFile.empty())
            {
                const auto includePath = Tools::prepareIncludePath(word);
                const auto currentFilePath =
                    (state->currentFile.parent_path() / includePath).lexically_normal();

                if (std::filesystem::exists(currentFilePath))
                {
                    word = currentFilePath.string();
                }
                else
                {
                    word = absoluteCommandModifierPath(command, includePath);
                }
            }
            else
            {
                word = absoluteCommandModifierPath(command, std::move(word));
            }
            command.append(word);
            return Action::Continue;
        }

        // Recognize interesting parts of C++ code:
        if (_isQuickMode and
            (word == Syntax::CppKeywords::Class or word == Syntax::CppKeywords::Struct or
             word == Syntax::CppKeywords::Int or word == Syntax::CppKeywords::Char or
             word == Syntax::CppKeywords::Namespace or
             word.starts_with(Syntax::CppKeywords::Main) or
             Tools::contains(word, Syntax::CppKeywords::DoubleColon) or
             Tools::contains(word, Syntax::CppKeywords::RoundBrackets)))
        {
            Log::debug("Finishing c++ file parsing early due to --quick flag");
            state->shouldFinish = true;
            isOneLineCommand = false;
            return Action::Break;
        }

        return Action::Continue;
    };

    for (const auto &character : std::as_const(line))
    {
        if (character == '"' and (isOneLineCommand or state->isProjectCommentBlock))
        {
            inQuotes = not inQuotes;
        }
        else if (Tools::isWhitespace(character) and not inQuotes) [[unlikely]]
        {
            if (word.empty())
            {
                // Skip indentation and long whitespace
                continue;
            }

            const auto action = processWord(word, state);

            if (action == Action::Break)
            {
                return;
            }
        }
        else [[likely]]
        {
            word.push_back(character);
        }
    }

    if (not word.empty())
    {
        processWord(word, state);
    }

    Log::verbose("Line is:", line);

    if (command.type == Syntax::Command::Unknown)
    {
        Log::verbose("No command found in line, skipping...");
        return;
    }

    if (command.isValid())
    {
        command.finalize(_arguments, _paths);

        Log::verbose("Parsed command:", command.whole());

        if (command.type == Syntax::Command::Include and
            not command.include().isLibrary and
            Tools::contains(_compiledFiles, command.value()))
        {
            Log::verbose("Skipping already compiled file:", command.value());
            return;
        }

        handleCommand(command, state);
    }
    else
    {
        _status = AppError::InvalidProjectCommand;
        // Skipping command handling when we are already parsing this file.
        // TODO: also skip parsing when this file was already parsed or compiled! Do not
        // duplicate the work!
        Log::verbose("Command is not valid, skipping...");
    }
}

void Parser::handleCommand(Command command, CppState *state)
{
    Log::verbose("Handling command", command.whole());
    if (not command.isValid())
    {
        return;
    }

    Log::information("Found command:", command.whole());

    bool hasPath = false;
    bool shouldAdd = false;

    if (command.type == Syntax::Command::Configure)
    {
        const auto base = state->currentFile.empty() ? workingDirectory()
                                                     : state->currentFile.parent_path();
        state->configuration = command.configuration();

        auto &configuration = state->configuration.value();
        const auto inputPath = std::filesystem::path(configuration.input);
        const auto outputPath = std::filesystem::path(configuration.output);
        configuration.input = (inputPath.is_absolute() ? inputPath : base / inputPath)
                                  .lexically_normal()
                                  .string();
        const auto sourceOutput =
            (outputPath.is_absolute() ? outputPath : base / outputPath)
                .lexically_normal();
        const auto relativeOutput =
            std::filesystem::relative(sourceOutput, workingDirectory());
        configuration.output =
            (_paths.buildDirectory / relativeOutput).lexically_normal().string();
    }
    else if (command.type == Syntax::Command::Replace)
    {
        if (not state->configuration.has_value())
        {
            Log::error("Found replacement without an active configuration:",
                       command.whole());
            _status = AppError::ConfigurationError;
            return;
        }

        auto &configuration = state->configuration.value();
        const auto &replacement = command.replacement();
        for (const auto &existing : configuration.replacements)
        {
            if (existing.token == replacement.token)
            {
                Log::error("Duplicate configuration replacement token:", existing.token);
                _status = AppError::ConfigurationError;
                return;
            }
        }

        auto replacementValue = replacement.value;
        if (replacementValue == "target.gibs.version()" or
            replacementValue == "target.version()")
        {
            replacementValue = state->id.version();
        }
        else if (replacementValue == "target.name()")
        {
            replacementValue = state->id.name();
        }
        else if (replacementValue.starts_with("target."))
        {
            Log::error("Unknown target configuration expression:", replacementValue);
            _status = AppError::ConfigurationError;
            return;
        }

        configuration.replacements.push_back({replacement.token, replacementValue});

        std::string error;
        if (not ConfigurationGenerator::generate(configuration.input,
                                                 configuration.output,
                                                 configuration.replacements, &error))
        {
            Log::error(error);
            _status = AppError::ConfigurationError;
        }
        else
        {
            addIncludePath(std::filesystem::path(configuration.output).parent_path());
        }
    }
    else if (command.type == Syntax::Command::Source)
    {
        shouldAdd = not state->currentFile.empty();
        hasPath = true;
    }
    else if (command.type == Syntax::Command::Tool)
    {
        shouldAdd = true;
    }
    else if (command.type == Syntax::Command::Tests)
    {
        _testSuites.emplace_back(command.tests());
    }
    else if (command.type == Syntax::Command::Library or
             command.type == Syntax::Command::Executable)
    {
        if (command.type == Syntax::Command::Executable and
            not command.executable().version.empty())
        {
            command.targetId.setVersion(command.executable().version);
            if (state->id == _project->id)
            {
                _project->id.setVersion(command.executable().version);
                state->id.setVersion(command.executable().version);
            }
        }

        //if this is first Target command, and/ or it is issued in main.cpp, assume
        //it is naming the whole project and executable
        if (command.type == Syntax::Command::Executable and
            not _projectIdAlreadySet and
            (state->id == _project->id or _isParsingTestProject))
        {
            const auto name = command.executable().name;
            Log::information("Auto-setting project name and executable name to:", name,
                             "based on command path:", command.path());
            const auto &commandId =
                _project->linkCommandIdFor(state->id, state->currentFile);
            if (commandId != NullCommandId)
            {
                _project->commandRef(commandId).setExecutableName(name);
            }
            else
            {
                Command link;
                link.targetId = state->id;
                link.type = Syntax::Command::Executable;
                link.append(name);
                link.finalize(_arguments, _paths);
                _project->addCommand(link);
            }
            _projectIdAlreadySet = true;
        }
        else
        {
            shouldAdd = true;

            if (command.type == Syntax::Command::Library)
            {
                // TODO: wrong library name is parsed
                auto name = command.library().name;
                Log::verbose("Preparing library target:", name,
                             "with path:", command.path());

                // Command link;
                command.type = Syntax::Command::Library;
                command.parentId =
                    _project->linkCommandIdFor(state->id, state->currentFile);
                command.targetId = TargetId(std::move(name), TargetId::Type::Library);
                command.targetId.setVersion(command.library().version);
                command.targetId.setRootDirectory(
                    _paths.absolutePath(command.targetId.name()));
                command.append(
                    std::filesystem::relative(command.targetId.name(), root()).string());
                command.finalize(_arguments, _paths);

                // Link a library to an executable target without making the library a
                // child of that executable. This keeps scheduling acyclic.
                if (command.parentId != NullCommandId)
                {
                    auto &linkCommand = _project->commandRef(command.parentId);
                    if (linkCommand.type == Syntax::Command::Executable)
                    {
                        linkCommand.addLinkObject(command.object().name);
                        command.parentId = NullCommandId;
                    }
                    else
                    {
                        command.parentId = NullCommandId;
                    }
                }

                // Ensure subsequent files are registered for compilation under this
                // library
                // TODO: go back to previous target when we go "out of scope"
                state->id = command.targetId;
            }
            else
            {
                Log::verbose("Preparing executable target:", command.executable().name);
                auto executableName = command.executable().name;
                TargetId executableId(std::move(executableName),
                                      TargetId::Type::Executable);
                executableId.setRootDirectory(
                    _paths.absolutePath(command.executable().name));
                state->id = executableId;
                command.targetId = executableId;
                for (const auto &library : _project->commands)
                {
                    if (library.type == Syntax::Command::Library)
                    {
                        command.addLinkObject(library.object().name);
                        for (const auto &define : library.object().defines)
                        {
                            if (std::find(command.object().defines.begin(),
                                          command.object().defines.end(),
                                          define) == command.object().defines.end())
                            {
                                command.objectReference().defines.emplace_back(define);
                            }
                        }
                    }
                }
            }
        }
    }
    else if (command.type == Syntax::Command::Include)
    {
        hasPath = true;

        if (command.include().isLibrary &&
            not command.include().libraryFlags.empty())
        {
            const auto linkId =
                _project->linkCommandIdFor(state->id, state->currentFile);
            if (linkId != NullCommandId)
            {
                auto &linkCommand = _project->commandRef(linkId);
                if (linkCommand.type == Syntax::Command::Executable)
                {
                    for (const auto &flag : command.include().libraryFlags)
                    {
                        linkCommand.addLinkObject(flag);
                    }
                }
            }
        }

        if (const auto &path = command.path(); not path.empty())
        {
            if (state->currentFile.extension() == Syntax::Extension::ProjectFile)
            {
                addIncludePath(path);
            }
        }
    }
    else if (command.type == Syntax::Command::Define)
    {
        const auto parentId =
            _project->linkCommandIdFor(state->id, state->currentFile);
        if (parentId != NullCommandId)
        {
            auto &parent = _project->commandRef(parentId);
            parent.objectReference().defines.emplace_back(command.value());
        }
        else
        {
            Log::warning("Could not apply define to target:", command.value());
        }
    }
    else if (command.type == Syntax::Command::Feature or
             command.type == Syntax::Command::Option)
    {
        command.parentId = _project->linkCommandIdFor(state->id, state->currentFile);

        Log::information(
            "Found an option:", Tools::inQuotes(command.option().name),
            "define name:", Tools::inQuotes(command.option().define()),
            "with default value:", Tools::boolToString(command.option().defaultValue),
            "is on?", Tools::boolToString(command.option().isOn),
            "parent ID:", command.parentId, "target ID:", command.targetId,
            "state target ID:", state->id);

        if (command.option().isOn)
        {
            auto &parent = _project->commandRef(command.parentId);
            parent.objectReference().defines.emplace_back(command.option().define());
        }
    }

    if (shouldAdd)
    {
        _project->addCommand(command);
    }

    const bool hasModifiers = command.hasModifiers();

    if (hasPath and hasModifiers)
    {
        const auto &toFind = command.type == Syntax::Command::Source
                                 ? command.object().source
                                 : command.path();

        Log::verbose("Command:", command.whole(), "has path:", hasPath,
                     "has mods:", Tools::boolToString(hasModifiers),
                     "type:", Syntax::commandString(command.type), "path:", toFind);

        const auto pathOptional = findFile(toFind);

        if (pathOptional.has_value()) [[likely]]
        {
            Log::verbose("Found:", pathOptional.value());
        }
        else [[unlikely]]
        {
            Log::warning("Could not find file:", toFind);
            _compiledFiles.emplace_back(toFind);
            return;
        }

        const auto path =
            pathOptional->is_absolute()
                ? pathOptional.value()
                : (_paths.workingDirectory / pathOptional.value()).lexically_normal();

        if (std::filesystem::path(path).extension() == Syntax::Extension::ProjectFile)
        {
            parseProjectFile(path, state->id);
        }
        else if (command.type == Syntax::Command::Source)
        {
            parseCppFile(path, state->id);
        }
        else if (command.type == Syntax::Command::Include)
        {
            // Log::verbose("is library:", command.include.isLibrary, "is path to file:",
            // path);

            if (command.include().isLibrary)
            {
                // Note: this is temporary library name based on folder. A real name
                // needs to be used once it becomes known (when some library file is
                // parsed and contains the name)
                // TODO: make sure IDs don't get duplicated for this library, check if
                // this library and folder is already known
                TargetId libraryId(command.include().libraryName(),
                                   TargetId::Type::Library);
                libraryId.setRootDirectory(
                    _paths.absolutePath(command.include().libraryName()));

                // Make library directory available as an include path so angle-bracket
                // includes inside library files can be resolved relative to that folder.
                addIncludePath(path);

                if (Tools::isPathToFile(path.string()))
                {
                    Log::verbose("Parsing", path, "as entry point of of library:",
                                 command.include().libraryName());
                    parseCppFile(path, libraryId);
                }
                else
                {
                    // Since we only have a path to a directory, we try to parse all
                    // files inside...
                    const std::filesystem::directory_entry dir(path);

                    for (auto const &it : std::filesystem::directory_iterator(dir))
                    {
                        if (it.is_regular_file())
                        {
                            Log::verbose("Parsing", it.path(),
                                         "to see if it is part of library:",
                                         command.include().libraryName());
                            parseCppFile(it.path(), libraryId);
                        }
                    }
                }
            }
            else if (Tools::isPathToFile(path.string()))
            {
                if (Tools::isHeaderFile(path.string()))
                {
                    parseCppFile(path, state->id);
                }
                else
                {
                    const auto pathOptional = findCppFile(path.string());
                    if (pathOptional.has_value())
                    {
                        parseCppFile(pathOptional.value(), state->id);
                    }
                    else
                    {
                        Log::error("Included file not found:", path);
                    }
                }
            }
            else if (not path.empty())
            {
                addIncludePath(path);
            }
        }
    }
    else
    {
        Log::verbose("Command:", command.whole(), "has path:", hasPath,
                     "has mods:", Tools::boolToString(hasModifiers),
                     "type:", Syntax::commandString(command.type));

        if (hasModifiers)
        {
            if (command.type == Syntax::Command::Feature or
                command.type == Syntax::Command::Option)
            {
                // Nothing to do
            }
        }
    }

    // TODO: handle non-compilation commands

    // TODO: start running commands immediately
}

Syntax::FileType Parser::fileType(const std::filesystem::path &path) const
{
    const auto &extension = path.extension();

    if (extension == Syntax::Extension::ProjectFile)
    {
        return Syntax::FileType::Project;
    }
    else if (extension == Syntax::Extension::CppFile1 or
             extension == Syntax::Extension::CppFile2 or
             extension == Syntax::Extension::CppFile3)
    {
        return Syntax::FileType::Cpp;
    }
    else if (extension == Syntax::Extension::CFile)
    {
        return Syntax::FileType::C;
    }
    else if (extension == Syntax::Extension::AssemblyFile1 or
             extension == Syntax::Extension::AssemblyFile2)
    {
        return Syntax::FileType::Assembly;
    }
    else if (extension == Syntax::Extension::HeaderFile1 or
             extension == Syntax::Extension::HeaderFile2 or
             extension == Syntax::Extension::HeaderFile3)
    {
        return Syntax::FileType::H;
    }
    else if (extension == Syntax::Extension::ObjectFile1 or
             extension == Syntax::Extension::ObjectFile2)
    {
        return Syntax::FileType::Object;
    }

    return Syntax::FileType::Other;
}

std::optional<std::filesystem::path> Parser::findFile(const std::string &name) const
{
    // TODO: add known files cache to speed things up

    Log::verbose("Looking for:", name);

    const std::filesystem::path namePath(name);

    // If the name is absolute, check it directly
    if (namePath.is_absolute())
    {
        if (std::filesystem::exists(namePath))
        {
            return std::filesystem::relative(namePath, workingDirectory());
        }
        return {};
    }

    // If the name contains a directory component, try resolving it relative to the
    // working directory first (this covers cases where modifiers have already been
    // converted to working-directory-relative paths).
    if (namePath.has_parent_path())
    {
        const auto candidate = workingDirectory() / namePath;
        if (std::filesystem::exists(candidate))
        {
            return std::filesystem::relative(candidate, workingDirectory());
        }
    }

    // Fall back to resolving relative to project root
    if (const std::filesystem::path current(root() / name);
        std::filesystem::exists(current))
    {
        return std::filesystem::relative(current, workingDirectory());
    }

    for (const auto &dir : _paths.includePaths)
    {
        if (dir.empty()) [[unlikely]]
        {
            continue;
        }

        const auto current = root() / dir;

        // Skip non-existent directories (e.g., system header paths like <string>)
        if (not std::filesystem::exists(current))
        {
            continue;
        }

        try
        {
            for (auto const &it : std::filesystem::directory_iterator(current))
            {
                if (it.exists() && it.path().filename() == namePath.filename())
                {
                    return std::filesystem::relative(it, workingDirectory());
                }
            }
        }
        catch (const std::filesystem::filesystem_error &)
        {
            // Ignore filesystem errors (e.g., permission denied, path not found)
            continue;
        }
    }

    return {};
}

std::optional<std::filesystem::path> Parser::findCppFile(const std::string &name) const
{
    Log::verbose("Cpp looking for:", name);

    if (Tools::isHeaderFile(name))
    {
        // Replace extension with cpp extension and then proceed with search
        std::filesystem::path path = name;
        path.replace_extension(Syntax::Extension::CppFile1);

        // TODO: modify this logic to look based on filename, take the extension into
        // account only after a match is found.

        if (auto option = findFile(path.string()); option.has_value())
        {
            Log::verbose("Found!", option.value());
            return option;
        }
        else
        {
            path.replace_extension(Syntax::Extension::CppFile2);

            if (auto option = findFile(path.string()); option.has_value())
            {
                Log::verbose("Found!", option.value());
                return option;
            }
            else
            {
                path.replace_extension(Syntax::Extension::CppFile3);

                if (auto option = findFile(path.string()); option.has_value())
                {
                    Log::verbose("Found!", option.value());
                    return option;
                }
                else
                {
                    path.replace_extension(Syntax::Extension::CFile);
                    if (auto option = findFile(path.string()); option.has_value())
                    {
                        Log::verbose("Found C!", option.value());
                        return option;
                    }
                }
            }
        }

        // TODO: also look in other directories (go through include paths)
    }

    return {};
}

void Parser::addIncludePath(const std::filesystem::path &path)
{
    auto absolutePath = path.is_absolute() ? path : workingDirectory() / path;

    // If path points to a file, use its parent directory.
    if (std::filesystem::exists(absolutePath) &&
        std::filesystem::is_regular_file(absolutePath))
    {
        absolutePath = absolutePath.parent_path();
    }

    // Only add existing directories as include paths.
    if (not std::filesystem::exists(absolutePath) ||
        not std::filesystem::is_directory(absolutePath))
    {
        return;
    }

    auto result = std::filesystem::relative(absolutePath, workingDirectory());
    // TODO: this will fail on Windows - fix
    // Ensure small relative include dirs are explicit by adding `./` prefix when
    // the relative path isn't already explicitly relative (starts with '.' or '/').
    std::string resultStr = result.string();
    if (!resultStr.empty() && resultStr.front() != '.' && resultStr.front() != '/')
    {
        resultStr = std::string("./") + resultStr;
        result = std::filesystem::path(resultStr);
    }

    if (result.empty() or result == Dot)
    {
        return;
    }

    const auto findResult =
        std::find(_paths.includePaths.cbegin(), _paths.includePaths.cend(), result);

    if (findResult != _paths.includePaths.cend())
    {
        return;
    }

    Log::information("Adding to include paths:", result);
    _paths.includePaths.emplace_back(result);
}

const std::filesystem::path &Parser::root() const
{
    return _paths.projectDirectory;
}

const std::filesystem::path &Parser::workingDirectory() const
{
    return _paths.workingDirectory;
}

void Parser::parseTestDirectories()
{
    for (const auto &suite : _testSuites)
    {
        const auto directory = suite.directory.lexically_normal();
        if (not std::filesystem::is_directory(directory))
        {
            Log::error("Tests directory does not exist:", directory);
            _status = AppError::ConfigurationError;
            return;
        }

        const auto isBuildOutput = [this](const std::filesystem::path &path)
        {
            const auto normalizedPath = path.lexically_normal();
            const auto buildDirectory = _paths.buildDirectory.lexically_normal();
            const auto relative = normalizedPath.lexically_relative(buildDirectory);
            return normalizedPath == buildDirectory ||
                   (not relative.empty() and *relative.begin() != "..");
        };

        if (suite.gtest)
        {
            std::vector<std::filesystem::path> sources;
            const auto collect = [this, &sources](const std::filesystem::path &path)
            {
                if (std::filesystem::is_regular_file(path) &&
                    fileType(path) == Syntax::FileType::Cpp)
                {
                    sources.emplace_back(path);
                }
            };

            if (suite.recursive)
            {
                for (auto entry = std::filesystem::recursive_directory_iterator(
                         directory,
                         std::filesystem::directory_options::skip_permission_denied);
                     entry != std::filesystem::recursive_directory_iterator(); ++entry)
                {
                    if (entry->is_directory() and isBuildOutput(entry->path()))
                    {
                        entry.disable_recursion_pending();
                        continue;
                    }
                    collect(entry->path());
                }
            }
            else
            {
                for (const auto &entry : std::filesystem::directory_iterator(directory))
                {
                    collect(entry.path());
                }
            }

            std::sort(sources.begin(), sources.end());
            if (sources.empty())
            {
                Log::error("No C++ test sources found in:", directory);
                _status = AppError::ConfigurationError;
                return;
            }

            parseTestProject(directory, {}, std::move(sources), true);
            continue;
        }

        const auto entryPointFor = [](const std::filesystem::path &currentDirectory)
        {
            const auto projectFile = currentDirectory / "main.gibs";
            const auto cppFile = currentDirectory / "main.cpp";
            return std::filesystem::exists(projectFile) ? projectFile
                   : std::filesystem::exists(cppFile)   ? cppFile
                                                        : std::filesystem::path{};
        };

        std::size_t discovered = 0;
        const auto rootEntryPoint = entryPointFor(directory);
        if (rootEntryPoint.has_filename())
        {
            parseTestProject(directory, rootEntryPoint, {}, false);
            ++discovered;
        }
        else if (suite.recursive)
        {
            for (auto entry = std::filesystem::recursive_directory_iterator(
                     directory,
                     std::filesystem::directory_options::skip_permission_denied);
                 entry != std::filesystem::recursive_directory_iterator(); ++entry)
            {
                if (not entry->is_directory())
                {
                    continue;
                }

                if (isBuildOutput(entry->path()))
                {
                    entry.disable_recursion_pending();
                    continue;
                }

                const auto entryPoint = entryPointFor(entry->path());
                if (entryPoint.has_filename())
                {
                    parseTestProject(entry->path(), entryPoint, {}, false);
                    ++discovered;
                    entry.disable_recursion_pending();
                }
            }
        }

        if (discovered == 0)
        {
            Log::error("No test project entry point (main.gibs or main.cpp) found in:",
                       directory);
            _status = AppError::ConfigurationError;
            return;
        }
    }
}

void Parser::parseTestProject(const std::filesystem::path &directory,
                              const std::filesystem::path &entryPoint,
                              std::vector<std::filesystem::path> sources,
                              const bool useGtest)
{
    const auto originalPaths = _paths;
    const auto originalCompiledFiles = _compiledFiles;
    const auto originalProjectIdAlreadySet = _projectIdAlreadySet;
    const auto originalIsParsingTestProject = _isParsingTestProject;
    const auto restore = Tools::ScopeGuard(
        [this, &originalPaths, &originalCompiledFiles, originalProjectIdAlreadySet,
         originalIsParsingTestProject]
        {
            _paths = originalPaths;
            _compiledFiles = originalCompiledFiles;
            _projectIdAlreadySet = originalProjectIdAlreadySet;
            _isParsingTestProject = originalIsParsingTestProject;
        });

    _paths.projectDirectory = directory;
    _paths.projectFile = entryPoint.extension() == Syntax::Extension::ProjectFile
                             ? entryPoint
                             : std::filesystem::path{};
    _paths.projectEntryPoint = entryPoint.extension() == Syntax::Extension::ProjectFile
                                   ? std::filesystem::path{}
                                   : entryPoint;
    _paths.workingDirectory = directory;
    const auto relativeDirectory =
        directory.lexically_relative(originalPaths.projectDirectory);
    std::string targetName = "test_" + relativeDirectory.generic_string();
    std::replace_if(
        targetName.begin(), targetName.end(), [](const unsigned char value)
        { return not std::isalnum(value) and value != '_'; }, '_');
    _paths.buildDirectory = originalPaths.buildDirectory / "tests" / targetName;
    _paths.includePaths.clear();
    addIncludePath(directory);
    for (const auto &includePath : originalPaths.includePaths)
    {
        addIncludePath(originalPaths.workingDirectory / includePath);
    }
    _projectIdAlreadySet = false;
    _isParsingTestProject = true;

    TargetId testId(std::move(targetName), TargetId::Type::Executable);
    testId.setRootDirectory(directory);

    Command link;
    link.type = Syntax::Command::Executable;
    link.targetId = testId;
    link.append(testId.name());
    link.finalize(_arguments, _paths);
    _project->addCommand(link);
    const auto linkId = link.id();
    _project->addTestTarget(linkId);

    if (useGtest)
    {
        const auto generatedMain = _paths.buildDirectory / "gtest_main.cpp";
        constexpr std::string_view generatedMainContents =
            "#include <gtest/gtest.h>\n"
            "int main(int argc, char **argv) {\n"
            "    ::testing::InitGoogleTest(&argc, argv);\n"
            "    return RUN_ALL_TESTS();\n"
            "}\n";
        std::error_code directoryError;
        std::filesystem::create_directories(generatedMain.parent_path(), directoryError);
        if (directoryError)
        {
            Log::error("Could not create generated GTest main directory:",
                       generatedMain.parent_path());
            _status = AppError::ConfigurationError;
            return;
        }

        bool writeGeneratedMain = true;
        std::error_code fileError;
        const bool generatedMainExists =
            std::filesystem::exists(generatedMain, fileError);
        if (fileError)
        {
            Log::error("Could not inspect generated GTest main:", generatedMain);
            _status = AppError::ConfigurationError;
            return;
        }

        if (generatedMainExists)
        {
            std::ifstream input(generatedMain);
            if (not input.is_open())
            {
                Log::error("Could not read generated GTest main:", generatedMain);
                _status = AppError::ConfigurationError;
                return;
            }

            const std::string existingContents{std::istreambuf_iterator<char>{input},
                                               std::istreambuf_iterator<char>{}};
            if (input.bad())
            {
                Log::error("Could not read generated GTest main:", generatedMain);
                _status = AppError::ConfigurationError;
                return;
            }
            writeGeneratedMain = existingContents != generatedMainContents;
        }

        if (writeGeneratedMain)
        {
            std::ofstream output(generatedMain);
            if (not output.is_open())
            {
                Log::error("Could not create generated GTest main:", generatedMain);
                _status = AppError::ConfigurationError;
                return;
            }
            output << generatedMainContents;
            output.close();
            if (not output)
            {
                Log::error("Could not write generated GTest main:", generatedMain);
                _status = AppError::ConfigurationError;
                return;
            }
        }

        auto &testLink = _project->commandRef(linkId);
        testLink.addLinkObject("-lgtest");
        testLink.addLinkObject("-pthread");
        sources.emplace_back(generatedMain);
    }

    if (_paths.projectFile.has_filename())
    {
        parseProjectFile(_paths.projectFile, testId);
    }
    if (_paths.projectEntryPoint.has_filename())
    {
        parseCppFile(_paths.projectEntryPoint, testId);
    }
    for (const auto &source : sources)
    {
        parseCppFile(source, testId);
    }

    if (_status == AppError::NoError)
    {
        _project->addTestRunner(_project->commandRef(linkId).executable().outputPath);
    }
}
