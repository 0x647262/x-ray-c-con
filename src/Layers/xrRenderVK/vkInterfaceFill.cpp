// vkInterfaceFill.cpp : see vkInterfaceFill.h.
//
// Also compiled by src/utils/r5_shader_validator (R5_STANDALONE_VALIDATOR): its
// own stdafx.h stands in for the engine's, so this file needs no conditional.

#include "stdafx.h"
#include "vkInterfaceFill.h"

namespace
{
constexpr u32 k_spv_magic = 0x07230203u;
constexpr size_t k_header_words = 5; // magic, version, generator, bound, schema
constexpr u32 k_version_1_4 = 0x00010400u;
constexpr u32 k_max_bound = 1u << 22; // sanity cap on the id bound of a module we allocate tables for

constexpr u32 k_op_entry_point = 15;
constexpr u32 k_op_type_bool = 20, k_op_type_int = 21, k_op_type_float = 22, k_op_type_vector = 23;
constexpr u32 k_op_type_pointer = 32;
constexpr u32 k_op_constant_null = 46;
constexpr u32 k_op_function = 54;
constexpr u32 k_op_function_call = 57;
constexpr u32 k_op_variable = 59;
constexpr u32 k_op_image_texel_pointer = 60;
constexpr u32 k_op_access_chain = 65, k_op_in_bounds_access_chain = 66, k_op_ptr_access_chain = 67,
              k_op_in_bounds_ptr_access_chain = 68;
constexpr u32 k_op_decorate = 71;
constexpr u32 k_op_copy_object = 83;

constexpr u32 k_dec_builtin = 11;
constexpr u32 k_dec_no_perspective = 13, k_dec_flat = 14, k_dec_patch = 15, k_dec_centroid = 16, k_dec_sample = 17;
constexpr u32 k_dec_location = 30, k_dec_component = 31, k_dec_index = 32;

constexpr u32 k_sc_input = 1, k_sc_output = 3, k_sc_private = 6;
constexpr u32 k_model_vertex = 0, k_model_fragment = 4;

constexpr u32 k_no_location = ~0u;

struct Variable
{
    size_t at;  // word index of the OpVariable
    u32 type;   // result type id (a pointer type)
    u32 id;
    u32 storage;
};

// What the rewriting and the interface queries need from one pass over the
// stream. Id-indexed tables are sized by the module's bound; every id read
// from the stream is range-checked before it indexes one.
struct Scan
{
    u32 bound = 0;
    u32 version = 0;
    u32 exec_model = ~0u; // first OpEntryPoint's execution model
    size_t first_function = 0;
    xr_vector<unsigned char> scalar_or_vector; // [type id]
    xr_vector<u32> pointee;                    // [pointer type id] -> pointee type id (0 = not a pointer)
    xr_vector<u32> location;                   // [id] -> Location decoration, k_no_location when none
    xr_vector<unsigned char> builtin;          // [id] -> BuiltIn-decorated
    xr_vector<Variable> variables;

    bool IsScalarVectorPointer(u32 ptr_type) const
    {
        if (ptr_type >= bound)
            return false;
        const u32 p = pointee[ptr_type];
        return p && p < bound && scalar_or_vector[p];
    }
};

// One pass over the module. FALSE for a malformed stream.
bool ScanModule(const u32* words, size_t count, Scan& s)
{
    if (!words || count < k_header_words || k_spv_magic != words[0])
        return false;
    s.version = words[1];
    s.bound = words[3];
    if (0 == s.bound || s.bound > k_max_bound)
        return false;
    s.first_function = count;
    s.scalar_or_vector.assign(s.bound, 0);
    s.pointee.assign(s.bound, 0);
    s.location.assign(s.bound, k_no_location);
    s.builtin.assign(s.bound, 0);

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        switch (op)
        {
        case k_op_entry_point:
            if (n >= 2 && ~0u == s.exec_model)
                s.exec_model = words[i + 1];
            break;
        case k_op_type_bool:
        case k_op_type_int:
        case k_op_type_float:
        case k_op_type_vector:
            if (n >= 2 && words[i + 1] < s.bound)
                s.scalar_or_vector[words[i + 1]] = 1;
            break;
        case k_op_type_pointer:
            if (n >= 4 && words[i + 1] < s.bound)
                s.pointee[words[i + 1]] = words[i + 3];
            break;
        case k_op_decorate:
            if (n >= 3 && words[i + 1] < s.bound)
            {
                if (k_dec_location == words[i + 2] && n >= 4)
                    s.location[words[i + 1]] = words[i + 3];
                else if (k_dec_builtin == words[i + 2])
                    s.builtin[words[i + 1]] = 1;
            }
            break;
        case k_op_variable:
            if (n >= 4 && s.first_function == count)
                s.variables.push_back(Variable{i, words[i + 1], words[i + 2], words[i + 3]});
            break;
        case k_op_function:
            if (s.first_function == count)
                s.first_function = i;
            break;
        default:
            break;
        }
        i += n;
    }
    return true;
}

// Location -> candidate for the zero-fill: fills cand_ids[id] = location for
// every rewritable Input variable. Returns the location bitmask.
u32 FillCandidates(const u32* words, size_t count, const Scan& s, xr_vector<u32>& cand_ids)
{
    xr_vector<unsigned char> is_candidate(s.bound, 0);
    for (const Variable& v : s.variables)
    {
        if (k_sc_input != v.storage || v.id >= s.bound)
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32 || !s.IsScalarVectorPointer(v.type))
            continue;
        is_candidate[v.id] = 1;
    }

    // A candidate that anything but an OpLoad reads through keeps its Input
    // storage class in the result type of that use: not rewritable. Only the
    // ops that can derive a pointer from a pointer are looked at - matching
    // every operand word would trip over literals that equal a variable id.
    for (size_t i = s.first_function; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        switch (op)
        {
        case k_op_access_chain:
        case k_op_in_bounds_access_chain:
        case k_op_ptr_access_chain:
        case k_op_in_bounds_ptr_access_chain:
        case k_op_copy_object:
        case k_op_image_texel_pointer:
            if (n >= 4 && words[i + 3] < s.bound)
                is_candidate[words[i + 3]] = 0;
            break;
        case k_op_function_call:
            for (u32 k = 4; k < n; ++k)
                if (words[i + k] < s.bound)
                    is_candidate[words[i + k]] = 0;
            break;
        default:
            break;
        }
        i += n;
    }

    u32 mask = 0;
    for (const Variable& v : s.variables)
        if (k_sc_input == v.storage && v.id < s.bound && is_candidate[v.id])
        {
            const u32 loc = s.location[v.id];
            mask |= 1u << loc;
            cand_ids[v.id] = loc;
        }
    return mask;
}

bool IsInterfaceOnlyDecoration(u32 d)
{
    return k_dec_location == d || k_dec_component == d || k_dec_flat == d || k_dec_no_perspective == d ||
        k_dec_centroid == d || k_dec_sample == d || k_dec_patch == d || k_dec_index == d;
}
} // namespace

u32 r5_spirv_vertex_output_locations(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_vertex != s.exec_model)
        return R5_IFACE_UNKNOWN;

    u32 mask = 0;
    for (const Variable& v : s.variables)
    {
        if (k_sc_output != v.storage)
            continue;
        if (v.id >= s.bound)
            return R5_IFACE_UNKNOWN;
        if (s.builtin[v.id])
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32 || !s.IsScalarVectorPointer(v.type))
            return R5_IFACE_UNKNOWN;
        mask |= 1u << loc;
    }
    return mask;
}

u32 r5_spirv_fragment_fill_candidates(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return 0;
    xr_vector<u32> ids(s.bound, k_no_location);
    return FillCandidates(words, count, s, ids);
}

bool r5_spirv_zero_fill_inputs(const u32* words, size_t count, u32 fill_mask, xr_vector<u32>& out)
{
    Scan s;
    if (0 == fill_mask || !ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return false;

    // target[id] = 1 for every Input variable that is rewritten.
    xr_vector<u32> cand(s.bound, k_no_location);
    FillCandidates(words, count, s, cand);
    xr_vector<unsigned char> target(s.bound, 0);
    u32 targets = 0;
    for (u32 id = 0; id < s.bound; ++id)
        if (k_no_location != cand[id] && ((fill_mask >> cand[id]) & 1u))
        {
            target[id] = 1;
            ++targets;
        }
    if (0 == targets)
        return false;

    xr_vector<u32> result;
    result.reserve(count + size_t(targets) * 8 + 8);
    result.insert(result.end(), words, words + k_header_words);
    u32 next_id = s.bound;

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;

        if (k_op_decorate == op && n >= 3 && words[i + 1] < s.bound && target[words[i + 1]] &&
            IsInterfaceOnlyDecoration(words[i + 2]))
        {
            // dropped: Private variables carry no interface decorations
        }
        else if (k_op_entry_point == op && s.version < k_version_1_4)
        {
            // OpEntryPoint <model> <id> <name...> <interface ids...>: below 1.4
            // the interface lists Input and Output variables only.
            size_t j = i + 3;
            bool terminated = false;
            while (j < i + n && !terminated)
            {
                const u32 w = words[j++];
                terminated = 0 == (w & 0x000000FFu) || 0 == (w & 0x0000FF00u) || 0 == (w & 0x00FF0000u) ||
                    0 == (w & 0xFF000000u);
            }
            if (!terminated)
                return false;
            const size_t head = result.size();
            result.insert(result.end(), words + i, words + j);
            for (size_t k = j; k < i + n; ++k)
                if (!(words[k] < s.bound && target[words[k]]))
                    result.push_back(words[k]);
            result[head] = (u32(result.size() - head) << 16) | k_op_entry_point;
        }
        else if (k_op_variable == op && n >= 4 && i < s.first_function && words[i + 2] < s.bound &&
                 target[words[i + 2]] && k_sc_input == words[i + 3])
        {
            const u32 pointee = s.pointee[words[i + 1]];
            const u32 ptr_id = next_id++;
            const u32 null_id = next_id++;
            // OpTypePointer Private <T>; OpConstantNull <T>; the variable with
            // that constant as its initialiser. T is declared before the Input
            // pointer type that named it, so all three are in order here.
            result.push_back((4u << 16) | k_op_type_pointer);
            result.push_back(ptr_id);
            result.push_back(k_sc_private);
            result.push_back(pointee);
            result.push_back((3u << 16) | k_op_constant_null);
            result.push_back(pointee);
            result.push_back(null_id);
            result.push_back((5u << 16) | k_op_variable);
            result.push_back(ptr_id);
            result.push_back(words[i + 2]);
            result.push_back(k_sc_private);
            result.push_back(null_id);
        }
        else
            result.insert(result.end(), words + i, words + i + n);
        i += n;
    }

    result[3] = next_id;
    out.swap(result);
    return true;
}
