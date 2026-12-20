#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool is_valid_utf8(const std::string &s) {
  size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c <= 0x7f) {
      ++i;
    } else if ((c & 0xe0) == 0xc0) {
      if (i + 1 >= s.size() || (s[i + 1] & 0xc0) != 0x80)
        return false;
      i += 2;
    } else if ((c & 0xf0) == 0xe0) {
      if (i + 2 >= s.size() || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80)
        return false;
      i += 3;
    } else if ((c & 0xf8) == 0xf0) {
      if (i + 3 >= s.size() || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80)
        return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

bool parse_locale_ini(const fs::path &path,
                      std::map<std::string, std::string> &entries,
                      std::string &error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "could not open " + path.string();
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string content = ss.str();
  if (!is_valid_utf8(content)) {
    error = "invalid UTF-8 encoding in " + path.string();
    return false;
  }

  std::istringstream lines(content);
  std::string line;
  int line_no = 0;
  while (std::getline(lines, line)) {
    ++line_no;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#' || line[0] == ';') {
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string::npos || eq == 0) {
      error = path.filename().string() + ":" + std::to_string(line_no) +
              " missing '='";
      return false;
    }
    const std::string key = line.substr(0, eq);
    const std::string val = line.substr(eq + 1);
    if (val.size() < 2 || val.front() != '"' || val.back() != '"') {
      error = path.filename().string() + ":" + std::to_string(line_no) +
              " value must be double-quoted for key " + key;
      return false;
    }
    const std::string inner = val.substr(1, val.size() - 2);
    if (inner.empty()) {
      error = path.filename().string() + ":" + std::to_string(line_no) +
              " empty value for key " + key;
      return false;
    }
    if (!entries.emplace(key, inner).second) {
      error = path.filename().string() + ":" + std::to_string(line_no) +
              " duplicate key " + key;
      return false;
    }
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::cerr << "Usage: locale-completeness-test <locale_dir> <src_dir>\n";
    return 1;
  }

  const fs::path locale_dir(argv[1]);
  const fs::path src_dir(argv[2]);

  std::map<std::string, std::string> canonical;
  std::string err;
  if (!parse_locale_ini(locale_dir / "en-US.ini", canonical, err)) {
    std::cerr << "FAIL: " << err << "\n";
    return 1;
  }
  if (canonical.size() < 60) {
    std::cerr << "FAIL: expected >= 60 keys in en-US.ini, got "
              << canonical.size() << "\n";
    return 1;
  }

  const std::vector<std::string> required_locales = {
      "en-US.ini", "lt-LT.ini", "es-ES.ini", "pt-BR.ini", "id-ID.ini",
      "de-DE.ini", "fr-FR.ini", "ja-JP.ini", "ko-KR.ini", "zh-CN.ini"};

  for (const std::string &name : required_locales) {
    const fs::path p = locale_dir / name;
    if (!fs::exists(p)) {
      std::cerr << "FAIL: missing required locale file " << p.string() << "\n";
      return 1;
    }
    std::map<std::string, std::string> localized;
    if (!parse_locale_ini(p, localized, err)) {
      std::cerr << "FAIL: " << err << "\n";
      return 1;
    }
    for (const auto &[k, v] : canonical) {
      if (localized.find(k) == localized.end()) {
        std::cerr << "FAIL: locale " << name << " missing key '" << k << "'\n";
        return 1;
      }
    }
    for (const auto &[k, v] : localized) {
      if (canonical.find(k) == canonical.end()) {
        std::cerr << "FAIL: locale " << name << " has unknown extra key '" << k
                  << "'\n";
        return 1;
      }
    }
  }

  // Verify every obs_module_text("...") literal in src/*.cpp exists in en-US.ini
  const std::regex key_re(R"(obs_module_text\s*\(\s*\"([^\"]+)\"\s*\))");
  std::set<std::string> referenced_keys;
  for (const auto &entry : fs::directory_iterator(src_dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".cpp") {
      continue;
    }
    std::ifstream in(entry.path());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    for (std::sregex_iterator it(text.begin(), text.end(), key_re), end;
         it != end; ++it) {
      const std::string key = (*it)[1].str();
      referenced_keys.insert(key);
      if (canonical.find(key) == canonical.end()) {
        std::cerr << "FAIL: " << entry.path().filename().string()
                  << " references missing locale key '" << key << "'\n";
        return 1;
      }
    }
  }

  std::cout << "PASS: Verified " << required_locales.size()
            << " locales with exact parity (" << canonical.size()
            << " keys each) and " << referenced_keys.size()
            << " C++ obs_module_text() references.\n";
  return 0;
}
