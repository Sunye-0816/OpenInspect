// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "python_cli.h"

#include <filesystem>

#include "packages.h"
#include "python_library.h"

namespace oi {
namespace cli {

namespace fs = std::filesystem;

bool parsePythonArg(const std::vector<std::string>& args, std::size_t* i, PythonArgs* out) {
    if (*i + 1 >= args.size()) return false;
    if (args[*i] == "--python-dir") {
        out->dir = args[++*i];
    } else if (args[*i] == "--python") {
        out->interpreter = args[++*i];
    } else {
        return false;
    }
    return true;
}

void loadPythonOperators(const PythonArgs& python, const std::string& beside, Registry* registry,
                         const std::function<void(const std::string&)>& report) {
    std::string dir = python.dir;
    if (dir.empty() && !beside.empty()) {
        dir = (fs::u8path(beside).parent_path() / "python").u8string();
    }
    if (dir.empty()) return;
    std::error_code ec;
    if (!python.dir.empty() && !fs::is_directory(fs::u8path(dir), ec)) {
        report("[python error] no such directory " + dir);
        return;
    }
    if (oi::python::listScripts(dir).empty()) return;

    oi::python::Runtime runtime;
    std::vector<oi::python::ReadScript> scripts;
    Status st = oi::python::findRuntime(oi::python::installedHome(), python.interpreter, &runtime);
    if (st.ok()) {
        oi::python::PackageStore packages(dir);
        packages.load();
        runtime.packages = packages.dir();
        oi::python::ScriptReader reader(runtime, dir);
        st = oi::python::registerScripts(&reader, registry, &scripts);
    }
    if (!st.ok()) report("[python error] " + st.message());
    for (const oi::python::ReadScript& read : scripts) {
        if (!read.script) report("[python error] " + read.name + ".py: " + read.problem.text());
    }
}

}  // namespace cli
}  // namespace oi
