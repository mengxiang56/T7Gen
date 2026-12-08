#pragma once

#include "core.hpp"
#include "io/parser_arena.hpp"
#include <algorithm>
#include <array>
#include <unordered_map>

namespace stdgen::placement {

// The original SMT placer iterates a hash table keyed by Net_P*. A net's
// address depends on earlier CDL records, even in subcircuits never placed.
// Replay the relevant allocation lifetimes with offsets; no native pointers
// or original process are needed. Sizes are for the shipped x86-64 ABI.
class ParserStorage : private ParserArena {
    using Chunk = ParserArena::Slot;
    Chunk string_rep(std::size_t length) { return take(25 + length); }

    struct PointerVector {
        std::size_t size = 0, capacity = 0;
        Chunk data;
    };
    void append(PointerVector& v) {
        if (v.size == v.capacity) {
            v.capacity = std::max<std::size_t>(1, 2*v.size);
            auto data = take(8*v.capacity);
            release(v.data);
            v.data = data;
        }
        ++v.size;
    }

    struct HashStorage {
        std::vector<Chunk> nodes;
        std::size_t buckets = 1;
        Chunk array;
    };
    HashStorage net_table, fet_table;
    std::unordered_map<std::size_t, bool> prime_policy;
    void insert(HashStorage& t, std::size_t node_bytes) {
        t.nodes.push_back(take(node_bytes));
        if (t.nodes.size() >= t.buckets) {
            prime_policy.rehash(2*t.buckets);
            t.buckets = prime_policy.bucket_count();
            auto data = take(8*t.buckets);
            release(t.array);
            t.array = data;
        }
    }
    void copy_table(const HashStorage& t, std::size_t node_bytes) {
        if (t.array.bytes) take(8*t.buckets);
        for (std::size_t n = 0; n < t.nodes.size(); ++n) take(node_bytes);
    }
    void destroy(HashStorage& t) {
        for (auto chunk : t.nodes) release(chunk);
        release(t.array);
        t = {};
    }

    std::vector<std::pair<std::string,std::size_t>> nets;
    std::unordered_map<std::string,PointerVector> terminals;
    PointerVector active_devices;
    Chunk cell_record, library_array, line_buffer, stream, token;
    std::size_t library_size = 0, library_capacity = 0, line_capacity = 0;

    bool intern(const std::string& name) {
        if (!terminals.try_emplace(name).second) return false;
        auto object = take(0x48); // Net_P
        nets.emplace_back(name, object.offset);
        insert(net_table, 32);
        return true;
    }

public:
    void start_line(const std::string& line, const std::string& first) {
        if (line.size() > line_capacity) {
            line_capacity = std::max(line.size(), 2*line_capacity);
            auto data = string_rep(line_capacity);
            release(line_buffer);
            line_buffer = data;
        }
        stream = string_rep(line.size());
        token = string_rep(first.size());
    }
    void finish_line() {
        release(token);
        release(stream);
    }

    void begin_cell(const std::vector<std::string>& fields) {
        cell_record = take(0x90);
        string_rep(fields[1].size());
        for (std::size_t i = 2; i < fields.size(); ++i) {
            const auto& name = fields[i];
            if (i > 2) {
                // Extracting the next port detaches the previous shared string.
                auto empty = string_rep(0);
                token = string_rep(name.size());
                release(empty);
            } else if (name.size() > fields[0].size()) {
                auto data = string_rep(std::max(name.size(), 2 * fields[0].size()));
                release(token);
                token = data;
            }
            if (intern(name)) token = {}; // Net_P owns the shared string.
        }
    }

    void device(const std::vector<std::string>& fields, const Fet& f, bool active) {
        const auto device_name = token;
        token = {}; // the device name is shared by FINFET_P
        const auto device_record = take(0x70);
        for (int pin = 0; pin < 4; ++pin) take(0x48);
        for (int pin = 0; pin < 4; ++pin) string_rep(1); // S,D,G,B port names
        // A discarded device releases its integer ID. The next record then
        // overwrites that hash entry, without allocating a second node.
        if (fet_table.nodes.size() == active_devices.size) insert(fet_table, 24);
        std::array<const std::string*,4> names{&f.drain,&f.gate,&f.source,&f.bulk};
        std::array<Chunk,4> args;
        for (std::size_t i=0; i<names.size(); ++i) args[i] = string_rep(names[i]->size());
        for (std::size_t i=0; i<names.size(); ++i)
            if (intern(*names[i])) args[i] = {};
        for (auto* n : names) {
            take(8); // Pin_sdg::nets, one pointer
            append(terminals.at(*n));
        }
        PointerVector device_nets;
        for (std::size_t pin=0; pin<names.size(); ++pin) append(device_nets);

        const std::size_t model_index = fields[5] == "/" ? 6 : 5;
        const auto model = string_rep(fields[model_index].size());
        Chunk field = string_rep(0);
        std::size_t capacity = 0;
        for (std::size_t i = model_index+1; i < fields.size(); ++i) {
            if (fields[i].size() > capacity) {
                capacity = std::max(fields[i].size(), 2*capacity);
                auto data = string_rep(capacity);
                release(field);
                field = data;
            }
            // L= and nfin= prefix checks use short, immediately released substrings.
            release(string_rep(2));
        }
        if (active) append(active_devices);
        else {
            release(device_nets.data);
            release(device_name);
            release(device_record);
        }
        release(model);
        for (auto it=args.rbegin(); it!=args.rend(); ++it) release(*it);
        release(field);
    }

    void finish_cell(Cell& cell) {
        // .ENDS copies the current cell into the library array. On array
        // growth earlier cells move and keep their existing backing stores.
        auto previous_array = library_array;
        if (library_size == library_capacity) {
            library_capacity = std::max<std::size_t>(1, 2*library_size);
            library_array = take(0x90*library_capacity);
        }
        copy_table(net_table,32);
        copy_table(fet_table,24);
        take(8*active_devices.size);
        if (library_array.offset != previous_array.offset) release(previous_array);
        ++library_size;
        release(active_devices.data);
        active_devices = {};
        destroy(fet_table);
        destroy(net_table);
        release(cell_record);
        terminals.clear();
        cell.parsed_nets.swap(nets);
    }
};
}
