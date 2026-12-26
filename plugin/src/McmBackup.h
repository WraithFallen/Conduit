#pragma once

#include <nlohmann/json.hpp>

// MCM Helper writes a changed option to Data\MCM\Settings at once, save or no save. Conduit
// copies that folder before its first press in an MCM, and can put it back. File work only: any thread.
namespace Conduit::McmBackup {
    using json = nlohmann::json;

    json Run(const std::string& action, bool older);   // status / backup / restore / keep
    json Ensure();   // before a press in an MCM: a backup of this launch exists, or an error (then nothing is pressed)
}
