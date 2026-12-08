#include "placement/placement_internal.hpp"
#include "tech/tsmc7/grid.hpp"
#include "io/parser_storage.hpp"
#include "placement/single_block.hpp"

#include <z3++.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <iostream>
#include <unistd.h>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace stdgen {
namespace {
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

using placement::is_supply;

Fet parse_device(const std::vector<std::string>& words) {
    if (words.size() < 7) throw std::runtime_error("expected name drain gate source bulk model nfin=N");
    static const std::set<std::string> pmodels = {
        "pmos_rvt", "pmos_lvt", "pmos_slvt", "pch_svt_mac", "pch_ulvt_mac"};
    static const std::set<std::string> nmodels = {
        "nmos_rvt", "nmos_lvt", "nmos_slvt", "nch_svt_mac", "nch_ulvt_mac"};
    const size_t model_word = words[5] == "/" ? 6 : 5;
    if (model_word >= words.size()) throw std::runtime_error("missing MOS model");
    const auto model = lower(words[model_word]);
    const bool pmos = pmodels.count(model);
    if (!pmos && !nmodels.count(model))
        std::cerr << "---UNKNOWN FET-TYPE!--- : " << model << " (using NMOS)\n";
    Fet fet{words[0], words[1], words[2], words[3], words[4], pmos, 0};
    fet.model = model;
    for (size_t i = model_word+1; i < words.size(); ++i) {
        auto field = lower(words[i]);
        // The original consumes nfin and L, and ignores ancillary model parameters.
        // Layout gate length comes from LG in the configuration.
        if (field.rfind("l=", 0) == 0) {
            fet.length = field.substr(2);
            continue;
        }
        if (field.rfind("nfin=", 0) != 0) {
            fet.other_parameters = true;
            continue;
        }
        const char* end = field.data() + field.size();
        auto parsed = std::from_chars(field.data() + 5, end, fet.fins);
        if (parsed.ec != std::errc{} || parsed.ptr != end || fet.fins <= 0)
            throw std::runtime_error("invalid nfin: " + words[i]);
    }
    if (fet.fins == 0) throw std::runtime_error("missing nfin on " + fet.name);
    return fet;
}

void split_fingers(Cell& cell) {
    const size_t original_count = cell.devices.size();
    std::set<std::string> names;
    for (const auto& fet : cell.devices) names.insert(fet.name);
    for (size_t i = 0; i < original_count; ++i) {
        const auto device = cell.devices[i];
        int remaining = device.fins;
        for (int index = 1; remaining > 2; ++index, remaining -= 2) {
            Fet finger = device;
            finger.name += "_" + std::to_string(index);
            finger.fins = 2;
            if (!names.insert(finger.name).second)
                throw std::runtime_error("split finger name already exists: " + finger.name);
            cell.devices.push_back(std::move(finger));
        }
        cell.devices[i].fins = remaining;
    }
}

void save_assertions(z3::optimize& opt) {
    z3::solver constraints(opt.ctx());
    constraints.add(opt.assertions());
    // Concurrent generators may share a working directory. Publish one complete snapshot.
    const auto tmp = "test.smt2." + std::to_string(::getpid());
    try {
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(tmp);
        out << constraints.to_smt2();
        out.close();
        std::filesystem::rename(tmp, "test.smt2");
    } catch (...) {
        std::remove(tmp.c_str());
        throw;
    }
}
}
namespace placement {
bool is_supply(const std::string& net) { return net == "VDD" || net == "VSS"; }



}

std::vector<Cell> read_cdl(const std::filesystem::path& path,bool local_shorts) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot read CDL " + path.string());
    std::vector<Cell> cells;
    bool inside = false;
    std::set<std::string> names;
    placement::ParserStorage storage;
    auto parse_statement = [&](const std::string& statement, size_t line) {
        std::istringstream input(statement);
        std::vector<std::string> words;
        for (std::string w; input >> w;) words.push_back(w);
        if (words.empty()) return;
        const auto kind = lower(words.front());
        storage.start_line(statement, words.front());
        try {
            if (kind == ".subckt") {
                if (inside || words.size() < 3) throw std::runtime_error("invalid .SUBCKT");
                inside = true;
                names.clear();
                cells.push_back({words[1], {words.begin() + 2, words.end()}, {}, cells.size()});
                storage.begin_cell(words);
            } else if (kind == ".ends") {
                if (!inside || words.size() > 2 || (words.size() == 2 && words[1] != cells.back().name))
                    throw std::runtime_error("unexpected .ENDS");
                storage.finish_cell(cells.back());
                split_fingers(cells.back());
                inside = false;
            } else if (inside) {
                auto fet = parse_device(words);
                if (!names.insert(fet.name).second) throw std::runtime_error("duplicate " + fet.name);
                bool active = fet.gate != "GATEDUMMY" && !(fet.drain == fet.source && is_supply(fet.drain));
                if (local_shorts && (n7::rail_capacitor(fet) ||
                    (n7::local_short(fet) && fet.gate==(fet.pmos ? "VDD" : "VSS")))) active=true;
                storage.device(words, fet, active);
                if (active) cells.back().devices.push_back(fet);
                else ++cells.back().filtered_devices;
            }
            storage.finish_line();
        } catch (const std::runtime_error& err) {
            throw std::runtime_error(path.string() + ":" + std::to_string(line) + ": " + err.what());
        }
    };
    std::string text, statement;
    std::vector<std::string> comments;
    size_t line = 0, start = 0;
    auto flush_statement = [&] {
        parse_statement(statement, start);
        for (const auto& comment : comments) {
            // Even an ignored comment is read through the original line stream.
            auto first = comment.find_first_not_of(" \t\r");
            auto end = comment.find_first_of(" \t\r", first);
            storage.start_line(comment, comment.substr(first, end-first));
            storage.finish_line();
        }
        comments.clear();
    };
    while (std::getline(in, text)) {
        ++line;
        auto comment = text.find('$');
        if (comment != std::string::npos) text.resize(comment);
        auto first = text.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        if (text[first] == '*') {
            comments.push_back(text);
            continue;
        }
        if (text[first] == '+') {
            if (statement.empty()) throw std::runtime_error("unattached CDL continuation at line " + std::to_string(line));
            statement += ' ' + text.substr(first + 1);
        } else {
            flush_statement();
            statement = text;
            start = line;
        }
    }
    flush_statement();
    if (inside) throw std::runtime_error("missing .ENDS for " + cells.back().name);
    if (cells.empty()) throw std::runtime_error("CDL contains no subcircuits");
    return cells;
}

namespace placement {
Placement solve_local(const Cell& cell, bool dump_smt) {
    return solve_single_block(cell, dump_smt ? save_assertions : nullptr);
}
}
}
