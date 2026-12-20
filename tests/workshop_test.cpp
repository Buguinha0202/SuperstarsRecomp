// Unit test for launcher Mods Workshop core logic (catalog parsing, ID sanitization, zip install/unwrap/remove).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "launcher/workshop.h"

namespace fs = std::filesystem;
using namespace nx::launcher::workshop;

static int run_py(const std::string& script) {
    const fs::path py = fs::temp_directory_path() / "mps_ws_test_gen.py";
    {
        std::ofstream f(py, std::ios::binary | std::ios::trunc);
        f << script;
    }
    const std::string cmd = "python \"" + py.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    fs::remove(py, ec);
    return rc;
}

int main() {
    // 1. sanitize_mod_id
    assert(sanitize_mod_id("pt-br-translation") == "pt-br-translation");
    assert(sanitize_mod_id("-hidden-mod") == "hidden-mod");
    assert(sanitize_mod_id(".staging") == "staging");
    assert(sanitize_mod_id("../evil/path") == "evilpath");
    assert(sanitize_mod_id("My Awesome Mod!") == "My-Awesome-Mod");
    assert(sanitize_mod_id("...") == "");
    assert(sanitize_mod_id("---") == "");

    // 2. parse_catalog_json
    std::vector<CatalogMod> mods;
    std::string err;
    assert(parse_catalog_json(R"({"schema_version":1,"mods":[]})", mods, err));
    assert(mods.empty());

    const std::string sample = R"({
      "schema_version": 1,
      "mods": [
        {
          "id": "pt-br",
          "name": "Tradu\u00e7\u00e3o PT-BR",
          "author": "Community",
          "version": "1.2.0",
          "category": "Translations",
          "description": "Texto \"teste\"\nLinha 2",
          "download_url": "https://example.com/pt-br.zip",
          "image_url": "https://example.com/pt-br.jpg",
          "size_bytes": 2048576
        }
      ]
    })";
    assert(parse_catalog_json(sample, mods, err));
    assert(mods.size() == 1);
    assert(mods[0].id == "pt-br");
    assert(mods[0].version == "1.2.0");
    assert(mods[0].image_url == "https://example.com/pt-br.jpg");
    assert(mods[0].size_bytes == 2048576);
    assert(mods[0].description.find('\n') != std::string::npos);

    assert(!parse_catalog_json("{not valid json", mods, err));
    assert(!parse_catalog_json(R"({"foo":1})", mods, err));

    // 3. End-to-end zip install / unwrap / update-disabled / invalid / remove
    const fs::path root = fs::temp_directory_path() / "mps_workshop_test_env";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "mods", ec);

    const std::string flat_zip = (root / "flat.zip").string();
    const std::string wrapped_zip = (root / "wrapped.zip").string();
    const std::string bad_zip = (root / "bad.zip").string();

    auto escape_py = [](std::string s) {
        std::string out;
        for (char c : s) out += (c == '\\' ? "\\\\" : std::string(1, c));
        return out;
    };

    const std::string gen_script =
        "import zipfile\n"
        "with zipfile.ZipFile('" + escape_py(flat_zip) + "', 'w') as z:\n"
        "    z.writestr('romfs/msg/test.txt', 'hello')\n"
        "with zipfile.ZipFile('" + escape_py(wrapped_zip) + "', 'w') as z:\n"
        "    z.writestr('MyMod/contents/01006FE013472000/romfs/data.bin', 'abc')\n"
        "with zipfile.ZipFile('" + escape_py(bad_zip) + "', 'w') as z:\n"
        "    z.writestr('readme.txt', 'no romfs here')\n";
    assert(run_py(gen_script) == 0);

    const fs::path mods_dir = root / "mods";
    std::string installed_id;

    // 3a. Flat romfs zip
    InstalledMeta m1{"flat-mod", "Flat Mod", "Tester", "1.0.0", true};
    assert(install_zip_to_mods_dir(flat_zip, mods_dir, "flat-mod", &m1, installed_id, err));
    assert(installed_id == "flat-mod");
    assert(fs::is_regular_file(mods_dir / "flat-mod" / "romfs" / "msg" / "test.txt"));
    assert(is_mod_installed(mods_dir, "flat-mod"));
    InstalledMeta rm1 = read_installed_meta(mods_dir, "flat-mod");
    assert(rm1.valid && rm1.version == "1.0.0" && rm1.name == "Flat Mod");

    // 3b. Wrapped Switch layout zip
    InstalledMeta m2{"wrapped-mod", "Wrapped Mod", "Tester", "2.0.0", true};
    assert(install_zip_to_mods_dir(wrapped_zip, mods_dir, "wrapped-mod", &m2, installed_id, err));
    assert(fs::is_regular_file(mods_dir / "wrapped-mod" / "contents" / "01006FE013472000" / "romfs" / "data.bin"));

    // 3c. Update over disabled mod preserves '-' prefix
    fs::rename(mods_dir / "flat-mod", mods_dir / "-flat-mod", ec);
    assert(!ec);
    InstalledMeta m1_upd{"flat-mod", "Flat Mod", "Tester", "1.1.0", true};
    assert(install_zip_to_mods_dir(flat_zip, mods_dir, "flat-mod", &m1_upd, installed_id, err));
    assert(fs::is_directory(mods_dir / "-flat-mod"));
    assert(!fs::is_directory(mods_dir / "flat-mod"));
    InstalledMeta rm1_upd = read_installed_meta(mods_dir, "flat-mod");
    assert(rm1_upd.valid && rm1_upd.version == "1.1.0");

    // 3d. Invalid zip rejected cleanly
    assert(!install_zip_to_mods_dir(bad_zip, mods_dir, "bad-mod", nullptr, installed_id, err));
    assert(!is_mod_installed(mods_dir, "bad-mod"));
    assert(!fs::exists(mods_dir / ".staging"));

    // 3e. Remove mod
    assert(remove_mod_from_dir(mods_dir, "flat-mod", err));
    assert(!is_mod_installed(mods_dir, "flat-mod"));
    assert(remove_mod_from_dir(mods_dir, "wrapped-mod", err));
    assert(!is_mod_installed(mods_dir, "wrapped-mod"));

    fs::remove_all(root, ec);
    std::puts("WORKSHOP_TEST PASSED");
    return 0;
}
