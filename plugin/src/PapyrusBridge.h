#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace PapyrusBridge {
        // Scan .psc source files and build a function catalog
        json ScanPapyrusSources();

        // Get cached catalog (scan on first call, cache for subsequent)
        json GetPapyrusCatalog();

        // Call a Papyrus function via the VM
        // className: the script class (e.g., "ConsoleUtil")
        // functionName: the function (e.g., "ExecuteCommand")
        // args: JSON array of arguments with type hints
        json CallPapyrusFunction(const std::string& className,
                                  const std::string& functionName,
                                  const json& args);

        // Get capabilities for a specific script class
        json GetScriptFunctions(const std::string& className);

        // List all Papyrus script instances currently attached to a reference
        json GetScriptsOnRef(const std::string& refFormIdHex);

        // Pending OnUpdate/OnUpdateGameTime timers, LOS checks and VM-side registrations for a ref ("all" = every one)
        json GetScriptTimers(const std::string& refFormIdHex);
    }

}
