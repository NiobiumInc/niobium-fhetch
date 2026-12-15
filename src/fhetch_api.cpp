// Copyright 2024-present Niobium Microsystems, Inc.
// Licensed under the Apache License, Version 2.0.
//
// FHETCH Polynomial IR API — client-side implementation.
//
// Each FHETCH instruction function records one operation into the trace
// via the TraceWriter. The server-side niobium-compiler parses the FHETCH
// trace and lowers it to internal hardware instructions.

#include "niobium/fhetch_api.h"
#include "niobium/checks.h"
#include "niobium/compiler.h"
#include "compiler_internal.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>

namespace niobium::detail {
// Defined at the bottom of this file with the sync latch it re-arms.
void rearm_fhetch_sync() noexcept;
}  // namespace niobium::detail

namespace niobium::fhetch {

// ============================================================================
// Synthetic address allocator
// ============================================================================

static std::atomic<uintptr_t> next_address_{0};

static uintptr_t alloc_address() {
    return next_address_.fetch_add(1, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------------
// Address -> modulus map. Populated as sr_* instructions are emitted; used by
// sync_fhetch_state_to_compiler() to resolve a modulus for each tagged
// single-residue input before replay().
// ----------------------------------------------------------------------------

static std::unordered_map<uintptr_t, uint64_t>& address_modulus_map() {
    static std::unordered_map<uintptr_t, uint64_t> map;
    return map;
}

static void remember_modulus(uintptr_t a, uint64_t q) {
    // The copy-sentinel modulus (0xFFFFFFFFFFFFFFFF, emitted with m=0 from
    // copy-style sr_addps %d, %s, 0) doesn't describe the polynomial's
    // actual modulus. But we still need *some* entry in the map: tagged
    // inputs that are only used in copy ops would otherwise be dropped
    // by sync_fhetch_state_to_compiler()'s mod_map.find guard, producing
    // unloaded live-in addresses at the secondary replay
    // (see tests/double_load reproducer).
    constexpr uint64_t COPY_SENTINEL = 0xFFFFFFFFFFFFFFFFULL;
    auto& m = address_modulus_map();
    auto it = m.find(a);
    if (it == m.end()) {
        // First mention — record whatever we have, sentinel or real.
        m.emplace(a, q);
    } else if (it->second == COPY_SENTINEL && q != COPY_SENTINEL) {
        // Upgrade sentinel → real modulus when a non-copy op finally
        // describes this address's actual modulus.
        it->second = q;
    }
    // else: first *real* modulus wins; ignore subsequent calls.
}

// ============================================================================
// Helper: emit a FHETCH instruction to the trace
// ============================================================================

// Register a modulus and return its table index.
static uint32_t midx(uint64_t q) {
    return niobium::detail::trace_writer().register_modulus(q);
}

// ---------------------------------------------------------------------------
// Instruction builders
// ---------------------------------------------------------------------------
// One helper per operand shape, mirroring OperandForm. Building an Instruction
// rather than formatting a line means text and binary come from the one writer,
// and the modulus normalization at write time is a field remap rather than a
// search-and-replace over formatted strings.
//
// Addresses narrow to the IR's 32 bits in TraceWriter::emit(), which refuses
// anything wider rather than truncating it into a different valid address.

static Instruction ir(FhOpcode op, uintptr_t d, uintptr_t s1) {
    Instruction inst;
    inst.opcode = op;
    inst.dest = static_cast<uint32_t>(d);
    inst.src1 = static_cast<uint32_t>(s1);
    return inst;
}

static void emit(const Instruction& inst) {
    niobium::detail::trace_writer().emit(inst);
}

/// dest, src1, src2, m=
static void emit_pp(FhOpcode op, uintptr_t d, uintptr_t s1, uintptr_t s2, uint64_t q) {
    auto inst = ir(op, d, s1);
    inst.src2 = static_cast<uint32_t>(s2);
    inst.modulus = midx(q);
    emit(inst);
}

/// dest, src1, src2 — non-integer, so there is no ring to reduce into
static void emit_pp_ni(FhOpcode op, uintptr_t d, uintptr_t s1, uintptr_t s2) {
    auto inst = ir(op, d, s1);
    inst.src2 = static_cast<uint32_t>(s2);
    emit(inst);
}

/// dest, src1, imm, m=
static void emit_ps(FhOpcode op, uintptr_t d, uintptr_t s1, uint64_t imm, uint64_t q) {
    auto inst = ir(op, d, s1);
    inst.immediate = imm;
    inst.modulus = midx(q);
    emit(inst);
}

/// dest, src1, imm — non-integer, so the immediate is floating point
static void emit_ps_ni(FhOpcode op, uintptr_t d, uintptr_t s1, double imm) {
    auto inst = ir(op, d, s1);
    inst.fp_immediate = imm;
    emit(inst);
}

/// dest, src1, m=
static void emit_un(FhOpcode op, uintptr_t d, uintptr_t s1, uint64_t q) {
    auto inst = ir(op, d, s1);
    inst.modulus = midx(q);
    emit(inst);
}

/// dest, src1
static void emit_un_ni(FhOpcode op, uintptr_t d, uintptr_t s1) {
    emit(ir(op, d, s1));
}

/// dest, src1, m= [, omega=] — omega absent when the caller chose no root
static void emit_ntt(FhOpcode op, uintptr_t d, uintptr_t s1, uint64_t q,
                     std::optional<uint64_t> omega) {
    auto inst = ir(op, d, s1);
    inst.modulus = midx(q);
    inst.omega = omega;
    emit(inst);
}

// ============================================================================
// Probe and input registries
// ============================================================================

struct ProbeEntry {
    std::string name;
    enum Kind { POLY, MRP_KIND, MRPA, SRPA } kind;
    Polynomial poly;
    MRP mrp;
    MRPArray mrpa;
    SRPArray srpa;
};

static std::vector<ProbeEntry>& probe_registry() {
    static std::vector<ProbeEntry> registry;
    return registry;
}

struct InputEntry {
    std::string name;
    enum Kind { POLY, MRP_KIND, MRPA, SRPA } kind;
    Polynomial poly;
    MRP mrp;
    MRPArray mrpa;
    SRPArray srpa;
    InputScope scope = InputScope::PerRequest;
};

static std::vector<InputEntry>& input_registry() {
    static std::vector<InputEntry> registry;
    return registry;
}

// The scope each name in input_registry() was tagged with; cleared with it.
static std::unordered_map<std::string, InputScope>& input_scopes() {
    static std::unordered_map<std::string, InputScope> scopes;
    return scopes;
}

// ============================================================================
// Impl structs
// ============================================================================

struct PolynomialImpl {
    uintptr_t address;
    uint64_t ring_dim;
    Format fmt;
    NumberType ntype;
    std::vector<uint64_t> int_data;
    std::vector<double> fp_data;

    PolynomialImpl(uint64_t rd, Format f, NumberType nt)
        : address(alloc_address()), ring_dim(rd), fmt(f), ntype(nt) {}
};

struct ScalarImpl {
    uintptr_t address;
    NumberType ntype;
    uint64_t int_value;
    double fp_value;

    ScalarImpl(NumberType nt, uint64_t iv, double fv)
        : address(alloc_address()), ntype(nt), int_value(iv), fp_value(fv) {}
};

struct SRPArrayImpl {
    std::vector<Polynomial> elements;
};

struct MRPImpl {
    ModuliBase base_;
    std::map<uint64_t, Polynomial> residues_;
    uint64_t ring_dim_;

    MRPImpl() : ring_dim_(0) {}
    MRPImpl(const ModuliBase& b, uint64_t rd) : base_(b), ring_dim_(rd) {
        for (auto q : b)
            residues_[q] = Polynomial::zeros(rd);
    }
};

struct MRSImpl {
    ModuliBase base_;
    std::map<uint64_t, Scalar> scalars_;

    MRSImpl() = default;
    explicit MRSImpl(const ModuliBase& b) : base_(b) {
        for (auto q : b)
            scalars_[q] = Scalar::from_int(0);
    }
};

struct MRPArrayImpl {
    std::vector<MRP> elements;
};

// ============================================================================
// Helper: create result polynomial from a template
// ============================================================================

static Polynomial make_result(const Polynomial& from, Format fmt) {
    if (from.number_type() == NumberType::NonInteger)
        return Polynomial::zeros_ni(from.ring_dimension(), fmt);
    return Polynomial::zeros(from.ring_dimension(), fmt);
}

static Polynomial make_result(const Polynomial& from) {
    return make_result(from, from.format());
}

// ============================================================================
// Polynomial
// ============================================================================

Polynomial::Polynomial() = default;
Polynomial::~Polynomial() = default;
Polynomial::Polynomial(const Polynomial&) = default;
Polynomial& Polynomial::operator=(const Polynomial&) = default;
Polynomial::Polynomial(Polynomial&&) noexcept = default;
Polynomial& Polynomial::operator=(Polynomial&&) noexcept = default;
Polynomial::Polynomial(std::shared_ptr<PolynomialImpl> p) : impl_(std::move(p)) {}

Polynomial Polynomial::zeros(uint64_t ring_dim, Format fmt) {
    return Polynomial(std::make_shared<PolynomialImpl>(ring_dim, fmt, NumberType::Integer));
}

Polynomial Polynomial::zeros_ni(uint64_t ring_dim, Format fmt) {
    return Polynomial(std::make_shared<PolynomialImpl>(ring_dim, fmt, NumberType::NonInteger));
}

Polynomial Polynomial::from_data(const std::vector<uint64_t>& components,
                                 uint64_t ring_dim, Format fmt) {
    auto p = std::make_shared<PolynomialImpl>(ring_dim, fmt, NumberType::Integer);
    p->int_data = components;
    return Polynomial(p);
}

Polynomial Polynomial::from_data(std::vector<uint64_t>&& components,
                                 uint64_t ring_dim, Format fmt) {
    auto p = std::make_shared<PolynomialImpl>(ring_dim, fmt, NumberType::Integer);
    p->int_data = std::move(components);
    return Polynomial(p);
}

Polynomial Polynomial::from_data_ni(const std::vector<double>& components,
                                    uint64_t ring_dim, Format fmt) {
    auto p = std::make_shared<PolynomialImpl>(ring_dim, fmt, NumberType::NonInteger);
    p->fp_data = components;
    return Polynomial(p);
}

uint64_t Polynomial::ring_dimension() const { return impl_ ? impl_->ring_dim : 0; }
NumberType Polynomial::number_type() const { return impl_ ? impl_->ntype : NumberType::Integer; }
Format Polynomial::format() const { return impl_ ? impl_->fmt : Format::Evaluation; }
bool Polynomial::is_valid() const { return impl_ != nullptr; }
PolynomialImpl* Polynomial::impl() const { return impl_.get(); }

const std::vector<uint64_t>& Polynomial::int_data() const {
    if (!impl_)
        throw std::runtime_error("Polynomial::int_data() called on invalid polynomial");
    if (impl_->ntype != NumberType::Integer)
        throw std::runtime_error("Polynomial::int_data() requires an Integer polynomial");
    return impl_->int_data;
}

// ============================================================================
// Scalar
// ============================================================================

Scalar::Scalar() = default;
Scalar::~Scalar() = default;
Scalar::Scalar(const Scalar&) = default;
Scalar& Scalar::operator=(const Scalar&) = default;
Scalar::Scalar(Scalar&&) noexcept = default;
Scalar& Scalar::operator=(Scalar&&) noexcept = default;
Scalar::Scalar(std::shared_ptr<ScalarImpl> p) : impl_(std::move(p)) {}

Scalar Scalar::from_int(uint64_t value) {
    return Scalar(std::make_shared<ScalarImpl>(NumberType::Integer, value, 0.0));
}

Scalar Scalar::from_double(double value) {
    return Scalar(std::make_shared<ScalarImpl>(NumberType::NonInteger, 0, value));
}

NumberType Scalar::number_type() const { return impl_ ? impl_->ntype : NumberType::Integer; }
bool Scalar::is_valid() const { return impl_ != nullptr; }
ScalarImpl* Scalar::impl() const { return impl_.get(); }

// ============================================================================
// SRPArray
// ============================================================================

SRPArray::SRPArray() : impl_(std::make_shared<SRPArrayImpl>()) {}
SRPArray::~SRPArray() = default;
SRPArray::SRPArray(const SRPArray&) = default;
SRPArray& SRPArray::operator=(const SRPArray&) = default;
SRPArray::SRPArray(SRPArray&&) noexcept = default;
SRPArray& SRPArray::operator=(SRPArray&&) noexcept = default;
SRPArray::SRPArray(std::shared_ptr<SRPArrayImpl> p) : impl_(std::move(p)) {}

SRPArray::SRPArray(size_t n) : impl_(std::make_shared<SRPArrayImpl>()) {
    impl_->elements.resize(n);
}

SRPArray::SRPArray(std::initializer_list<Polynomial> polys)
    : impl_(std::make_shared<SRPArrayImpl>()) {
    impl_->elements.assign(polys.begin(), polys.end());
}

size_t SRPArray::length() const { return impl_ ? impl_->elements.size() : 0; }

Polynomial& SRPArray::operator[](size_t i) {
    if (!impl_ || i >= impl_->elements.size())
        throw std::out_of_range("SRPArray index out of range");
    return impl_->elements[i];
}

const Polynomial& SRPArray::operator[](size_t i) const {
    if (!impl_ || i >= impl_->elements.size())
        throw std::out_of_range("SRPArray index out of range");
    return impl_->elements[i];
}

void SRPArray::append(const Polynomial& p) {
    if (impl_) impl_->elements.push_back(p);
}

bool SRPArray::is_valid() const { return impl_ != nullptr; }
SRPArrayImpl* SRPArray::impl() const { return impl_.get(); }

// ============================================================================
// MRP
// ============================================================================

MRP::MRP() : impl_(std::make_shared<MRPImpl>()) {}
MRP::~MRP() = default;
MRP::MRP(const MRP&) = default;
MRP& MRP::operator=(const MRP&) = default;
MRP::MRP(MRP&&) noexcept = default;
MRP& MRP::operator=(MRP&&) noexcept = default;
MRP::MRP(std::shared_ptr<MRPImpl> p) : impl_(std::move(p)) {}

MRP::MRP(const ModuliBase& base, uint64_t ring_dim)
    : impl_(std::make_shared<MRPImpl>(base, ring_dim)) {}

MRP MRP::from_pairs(const std::vector<std::pair<Polynomial, uint64_t>>& pairs) {
    auto impl = std::make_shared<MRPImpl>();
    for (const auto& [poly, q] : pairs) {
        impl->base_.push_back(q);
        impl->residues_[q] = poly;
    }
    if (!pairs.empty() && pairs[0].first.is_valid())
        impl->ring_dim_ = pairs[0].first.ring_dimension();
    return MRP(impl);
}

const ModuliBase& MRP::base() const {
    static const ModuliBase empty;
    return impl_ ? impl_->base_ : empty;
}

size_t MRP::num_residues() const { return impl_ ? impl_->base_.size() : 0; }

Polynomial& MRP::operator[](uint64_t q) {
    if (!impl_) throw std::out_of_range("MRP is empty");
    auto it = impl_->residues_.find(q);
    if (it == impl_->residues_.end())
        throw std::out_of_range("Modulus not in MRP base");
    return it->second;
}

const Polynomial& MRP::operator[](uint64_t q) const {
    if (!impl_) throw std::out_of_range("MRP is empty");
    auto it = impl_->residues_.find(q);
    if (it == impl_->residues_.end())
        throw std::out_of_range("Modulus not in MRP base");
    return it->second;
}

bool MRP::is_valid() const { return impl_ != nullptr && !impl_->base_.empty(); }
MRPImpl* MRP::impl() const { return impl_.get(); }

// ============================================================================
// MRS
// ============================================================================

MRS::MRS() : impl_(std::make_shared<MRSImpl>()) {}
MRS::~MRS() = default;
MRS::MRS(const MRS&) = default;
MRS& MRS::operator=(const MRS&) = default;
MRS::MRS(MRS&&) noexcept = default;
MRS& MRS::operator=(MRS&&) noexcept = default;
MRS::MRS(std::shared_ptr<MRSImpl> p) : impl_(std::move(p)) {}

MRS::MRS(const ModuliBase& base) : impl_(std::make_shared<MRSImpl>(base)) {}

MRS MRS::from_pairs(const std::vector<std::pair<Scalar, uint64_t>>& pairs) {
    auto impl = std::make_shared<MRSImpl>();
    for (const auto& [s, q] : pairs) {
        impl->base_.push_back(q);
        impl->scalars_[q] = s;
    }
    return MRS(impl);
}

const ModuliBase& MRS::base() const {
    static const ModuliBase empty;
    return impl_ ? impl_->base_ : empty;
}

size_t MRS::num_residues() const { return impl_ ? impl_->base_.size() : 0; }

Scalar& MRS::operator[](uint64_t q) {
    if (!impl_) throw std::out_of_range("MRS is empty");
    auto it = impl_->scalars_.find(q);
    if (it == impl_->scalars_.end())
        throw std::out_of_range("Modulus not in MRS base");
    return it->second;
}

const Scalar& MRS::operator[](uint64_t q) const {
    if (!impl_) throw std::out_of_range("MRS is empty");
    auto it = impl_->scalars_.find(q);
    if (it == impl_->scalars_.end())
        throw std::out_of_range("Modulus not in MRS base");
    return it->second;
}

bool MRS::is_valid() const { return impl_ != nullptr && !impl_->base_.empty(); }
MRSImpl* MRS::impl() const { return impl_.get(); }

// ============================================================================
// MRPArray
// ============================================================================

MRPArray::MRPArray() : impl_(std::make_shared<MRPArrayImpl>()) {}
MRPArray::~MRPArray() = default;
MRPArray::MRPArray(const MRPArray&) = default;
MRPArray& MRPArray::operator=(const MRPArray&) = default;
MRPArray::MRPArray(MRPArray&&) noexcept = default;
MRPArray& MRPArray::operator=(MRPArray&&) noexcept = default;
MRPArray::MRPArray(std::shared_ptr<MRPArrayImpl> p) : impl_(std::move(p)) {}

MRPArray::MRPArray(size_t n) : impl_(std::make_shared<MRPArrayImpl>()) {
    impl_->elements.resize(n);
}

MRPArray::MRPArray(std::initializer_list<MRP> mrps)
    : impl_(std::make_shared<MRPArrayImpl>()) {
    impl_->elements.assign(mrps.begin(), mrps.end());
}

size_t MRPArray::length() const { return impl_ ? impl_->elements.size() : 0; }

MRP& MRPArray::operator[](size_t i) {
    if (!impl_ || i >= impl_->elements.size())
        throw std::out_of_range("MRPArray index out of range");
    return impl_->elements[i];
}

const MRP& MRPArray::operator[](size_t i) const {
    if (!impl_ || i >= impl_->elements.size())
        throw std::out_of_range("MRPArray index out of range");
    return impl_->elements[i];
}

void MRPArray::append(const MRP& m) {
    if (impl_) impl_->elements.push_back(m);
}

bool MRPArray::is_valid() const { return impl_ != nullptr; }
MRPArrayImpl* MRPArray::impl() const { return impl_.get(); }

// ============================================================================
// Epoch reset
// ============================================================================

void reset_for_epoch() {
    next_address_.store(0, std::memory_order_relaxed);
    input_registry().clear();
    input_scopes().clear();
    probe_registry().clear();
    // next_address_ rolls back to 0, so the prior epoch's entries would
    // shadow this epoch's first-write-wins inserts.
    address_modulus_map().clear();
    // Fresh registries need a fresh sync (see g_synced_since_reset below).
    niobium::detail::rearm_fhetch_sync();
}

// ============================================================================
// INPUT / OUTPUT TAGGING
// ============================================================================

namespace {

const char* input_scope_name(InputScope scope) {
    return scope == InputScope::Fixed ? "InputScope::Fixed" : "InputScope::PerRequest";
}

// Refuses, before anything is recorded, a Fixed name containing '.' and a
// name tagged before (since the last reset_for_epoch) with the other scope.
void claim_input_scope(const std::string& name, InputScope scope) {
    if (scope == InputScope::Fixed && name.find('.') != std::string::npos)
        throw std::runtime_error("tag_input('" + name +
                                 "'): an input tagged InputScope::Fixed may not have a '.' in its name");
    const auto [known, fresh] = input_scopes().emplace(name, scope);
    if (!fresh && known->second != scope)
        throw std::runtime_error("tag_input('" + name + "'): tagged " + input_scope_name(scope) +
                                 ", but it was tagged " + input_scope_name(known->second) +
                                 " before; one input name takes one scope");
}

}  // namespace

void tag_input(const std::string& name, const Polynomial& p, InputScope scope) {
    claim_input_scope(name, scope);
    InputEntry e; e.name = name; e.kind = InputEntry::POLY; e.poly = p; e.scope = scope;
    input_registry().push_back(std::move(e));
}

void tag_input(const std::string& name, const MRP& m, InputScope scope) {
    claim_input_scope(name, scope);
    InputEntry e; e.name = name; e.kind = InputEntry::MRP_KIND; e.mrp = m; e.scope = scope;
    input_registry().push_back(std::move(e));
}

void tag_input(const std::string& name, const MRPArray& arr, InputScope scope) {
    claim_input_scope(name, scope);
    InputEntry e; e.name = name; e.kind = InputEntry::MRPA; e.mrpa = arr; e.scope = scope;
    input_registry().push_back(std::move(e));
}

void tag_input(const std::string& name, const SRPArray& arr, InputScope scope) {
    claim_input_scope(name, scope);
    InputEntry e; e.name = name; e.kind = InputEntry::SRPA; e.srpa = arr; e.scope = scope;
    input_registry().push_back(std::move(e));
}

void tag_input(const std::string& name, const Polynomial& p) { tag_input(name, p, InputScope::PerRequest); }
void tag_input(const std::string& name, const MRP& m) { tag_input(name, m, InputScope::PerRequest); }
void tag_input(const std::string& name, const MRPArray& arr) { tag_input(name, arr, InputScope::PerRequest); }
void tag_input(const std::string& name, const SRPArray& arr) { tag_input(name, arr, InputScope::PerRequest); }

void tag_output(const std::string& name, const Polynomial& p) {
    niobium::detail::trace_writer().comment(
        "output " + name + " %" + std::to_string(p.impl()->address));
    ProbeEntry e; e.name = name; e.kind = ProbeEntry::POLY; e.poly = p;
    probe_registry().push_back(std::move(e));
}

void tag_output(const std::string& name, const MRP& m) {
    for (auto q : m.base())
        niobium::detail::trace_writer().comment(
            "output " + name + " %" + std::to_string(m[q].impl()->address));
    ProbeEntry e; e.name = name; e.kind = ProbeEntry::MRP_KIND; e.mrp = m;
    probe_registry().push_back(std::move(e));
}

void tag_output(const std::string& name, const MRPArray& arr) {
    ProbeEntry e; e.name = name; e.kind = ProbeEntry::MRPA; e.mrpa = arr;
    probe_registry().push_back(std::move(e));
}

void tag_output(const std::string& name, const SRPArray& arr) {
    ProbeEntry e; e.name = name; e.kind = ProbeEntry::SRPA; e.srpa = arr;
    probe_registry().push_back(std::move(e));
}

uint64_t get_input_ring_dimension() {
    for (const auto& input : input_registry()) {
        switch (input.kind) {
        case InputEntry::POLY:
            if (input.poly.is_valid() && input.poly.ring_dimension() > 0)
                return input.poly.ring_dimension();
            break;
        case InputEntry::MRP_KIND:
            if (input.mrp.is_valid() && !input.mrp.base().empty()) {
                const auto& p = input.mrp[input.mrp.base()[0]];
                if (p.is_valid() && p.ring_dimension() > 0)
                    return p.ring_dimension();
            }
            break;
        case InputEntry::MRPA:
            if (input.mrpa.length() > 0 && input.mrpa[0].is_valid()) {
                const auto& b = input.mrpa[0].base();
                if (!b.empty()) return input.mrpa[0][b[0]].ring_dimension();
            }
            break;
        case InputEntry::SRPA:
            if (input.srpa.length() > 0 && input.srpa[0].is_valid())
                return input.srpa[0].ring_dimension();
            break;
        }
    }
    return 0;
}

void save_input_data() {
    // TODO: Serialize input polynomial data to JSON for server consumption
    auto& registry = input_registry();
    if (registry.empty()) return;
    std::cout << "[FHETCH] " << registry.size() << " inputs registered" << std::endl;
}

void save_probe_outputs() {
    // TODO: Serialize output probe metadata to JSON for server consumption
    auto& registry = probe_registry();
    if (registry.empty()) return;
    std::cout << "[FHETCH] " << registry.size() << " outputs registered" << std::endl;
}

// ============================================================================
// BASELINE INSTRUCTIONS
// ============================================================================

Polynomial sr_addp(const Polynomial& a, const Polynomial& b, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(b.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_pp(FH_SR_ADDP, result.impl()->address, a.impl()->address, b.impl()->address, q);
    return result;
}

void bind_modulus(const Polynomial& p, uint64_t q) {
    // Metadata-only: records the address→modulus binding (upgrading a copy
    // sentinel) without emitting any instruction. For callers that record a
    // canonical sentinel-modulus op (copy / eval morph) but know the
    // residue's real modulus, which captured output shapes need for
    // transport probe serialization.
    remember_modulus(p.impl()->address, q);
}

Polynomial sr_addps(const Polynomial& a, const Scalar& s, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ps(FH_SR_ADDPS, result.impl()->address, a.impl()->address, s.impl()->int_value, q);
    return result;
}

Polynomial sr_addps_coeff(const Polynomial& a, const Scalar& s, uint64_t q) {
    auto result = make_result(a, Format::Coefficient);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ps(FH_SR_ADDPS_COEFF, result.impl()->address, a.impl()->address, s.impl()->int_value, q);
    return result;
}

Polynomial sr_negp(const Polynomial& a, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_un(FH_SR_NEGP, result.impl()->address, a.impl()->address, q);
    return result;
}

Polynomial sr_subp(const Polynomial& a, const Polynomial& b, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(b.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_pp(FH_SR_SUBP, result.impl()->address, a.impl()->address, b.impl()->address, q);
    return result;
}

Polynomial sr_subps(const Polynomial& a, const Scalar& s, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ps(FH_SR_SUBPS, result.impl()->address, a.impl()->address, s.impl()->int_value, q);
    return result;
}

Polynomial sr_subps_coeff(const Polynomial& a, const Scalar& s, uint64_t q) {
    auto result = make_result(a, Format::Coefficient);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ps(FH_SR_SUBPS_COEFF, result.impl()->address, a.impl()->address, s.impl()->int_value, q);
    return result;
}

Polynomial sr_mulp(const Polynomial& a, const Polynomial& b, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(b.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_pp(FH_SR_MULP, result.impl()->address, a.impl()->address, b.impl()->address, q);
    return result;
}

Polynomial sr_mulps(const Polynomial& a, const Scalar& s, uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ps(FH_SR_MULPS, result.impl()->address, a.impl()->address, s.impl()->int_value, q);
    return result;
}

// Throws unless `omega` is a primitive 2N-th root of unity mod q, N being
// `ring_dim`. `what` names the caller and, for an MRP, the residue.
static void require_ntt_root(const std::string& what, uint64_t omega,
                             uint64_t ring_dim, uint64_t q) {
    if (!niobium::is_primitive_2n_root(omega, ring_dim, q))
        throw std::invalid_argument(
            what + ": omega " + std::to_string(omega) +
            " is not a primitive 2N-th root of unity mod " + std::to_string(q) +
            " for N = " + std::to_string(ring_dim));
}

// Throws unless `omegas` holds one valid root per residue of x, in base order.
static void require_ntt_roots(const std::string& what, const MRP& x,
                              const std::vector<uint64_t>& omegas) {
    const auto& base = x.base();
    if (omegas.size() != base.size())
        throw std::invalid_argument(what + ": expected one root per residue (" +
                                    std::to_string(base.size()) + "), got " +
                                    std::to_string(omegas.size()));
    for (size_t i = 0; i < base.size(); ++i)
        require_ntt_root(what + " residue " + std::to_string(i), omegas[i],
                         x[base[i]].ring_dimension(), base[i]);
}

// Records one sr_ntt or sr_intt, carrying `omega` when the caller chose a
// root. Callers validate a chosen root first.
static Polynomial record_ntt(FhOpcode op, const Polynomial& a, uint64_t q,
                             std::optional<uint64_t> omega) {
    auto result = make_result(a, op == FH_SR_NTT ? Format::Evaluation : Format::Coefficient);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_ntt(op, result.impl()->address, a.impl()->address, q, omega);
    return result;
}

Polynomial sr_ntt(const Polynomial& a, uint64_t q) {
    return record_ntt(FH_SR_NTT, a, q, std::nullopt);
}

Polynomial sr_ntt_with_root(const Polynomial& a, uint64_t q, uint64_t omega) {
    require_ntt_root("sr_ntt_with_root", omega, a.ring_dimension(), q);
    return record_ntt(FH_SR_NTT, a, q, omega);
}

Polynomial sr_intt(const Polynomial& a, uint64_t q) {
    return record_ntt(FH_SR_INTT, a, q, std::nullopt);
}

Polynomial sr_intt_with_root(const Polynomial& a, uint64_t q, uint64_t omega) {
    require_ntt_root("sr_intt_with_root", omega, a.ring_dimension(), q);
    return record_ntt(FH_SR_INTT, a, q, omega);
}

Polynomial sr_permute(const Polynomial& a,
                      const std::vector<uint64_t>& /*srcs*/,
                      const std::vector<int>& /*signs*/,
                      uint64_t q) {
    auto result = make_result(a);
    remember_modulus(a.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    emit_un(FH_SR_PERMUTE, result.impl()->address, a.impl()->address, q);
    return result;
}

void halt() {
    emit(ir(FH_HALT, 0, 0));
}

// ============================================================================
// OPTIONAL OPERATIONS — non-integer arithmetic
// ============================================================================

Polynomial sr_addp_ni(const Polynomial& a, const Polynomial& b) {
    auto result = make_result(a);
    emit_pp_ni(FH_SR_ADDP_NI, result.impl()->address, a.impl()->address, b.impl()->address);
    return result;
}

Polynomial sr_addps_ni(const Polynomial& a, const Scalar& s) {
    auto result = make_result(a);
    emit_ps_ni(FH_SR_ADDPS_NI, result.impl()->address, a.impl()->address, s.impl()->fp_value);
    return result;
}

Polynomial sr_addps_coeff_ni(const Polynomial& a, const Scalar& s) {
    auto result = make_result(a, Format::Coefficient);
    emit_ps_ni(FH_SR_ADDPS_COEFF_NI, result.impl()->address, a.impl()->address, s.impl()->fp_value);
    return result;
}

Polynomial sr_negp_ni(const Polynomial& a) {
    auto result = make_result(a);
    emit_un_ni(FH_SR_NEGP_NI, result.impl()->address, a.impl()->address);
    return result;
}

Polynomial sr_subp_ni(const Polynomial& a, const Polynomial& b) {
    auto result = make_result(a);
    emit_pp_ni(FH_SR_SUBP_NI, result.impl()->address, a.impl()->address, b.impl()->address);
    return result;
}

Polynomial sr_subps_ni(const Polynomial& a, const Scalar& s) {
    auto result = make_result(a);
    emit_ps_ni(FH_SR_SUBPS_NI, result.impl()->address, a.impl()->address, s.impl()->fp_value);
    return result;
}

Polynomial sr_subps_coeff_ni(const Polynomial& a, const Scalar& s) {
    auto result = make_result(a, Format::Coefficient);
    emit_ps_ni(FH_SR_SUBPS_COEFF_NI, result.impl()->address, a.impl()->address, s.impl()->fp_value);
    return result;
}

Polynomial sr_mulp_ni(const Polynomial& a, const Polynomial& b) {
    auto result = make_result(a);
    emit_pp_ni(FH_SR_MULP_NI, result.impl()->address, a.impl()->address, b.impl()->address);
    return result;
}

Polynomial sr_mulps_ni(const Polynomial& a, const Scalar& s) {
    auto result = make_result(a);
    emit_ps_ni(FH_SR_MULPS_NI, result.impl()->address, a.impl()->address, s.impl()->fp_value);
    return result;
}

// ============================================================================
// OPTIONAL OPERATIONS — Fourier transforms
// ============================================================================

Polynomial sr_ft(const Polynomial& a) {
    auto result = make_result(a, Format::Evaluation);
    emit_un_ni(FH_SR_FT, result.impl()->address, a.impl()->address);
    return result;
}

Polynomial sr_ift(const Polynomial& a) {
    auto result = make_result(a, Format::Coefficient);
    emit_un_ni(FH_SR_IFT, result.impl()->address, a.impl()->address);
    return result;
}

// ============================================================================
// OPTIONAL OPERATIONS — coefficient access
// ============================================================================

Scalar sr_coeff_extract(const Polynomial& /*p*/, uint64_t /*i*/) {
    return Scalar::from_int(0);  // TODO
}

Polynomial sr_coeff_assign(const Polynomial& p, uint64_t /*i*/, const Scalar& /*val*/) {
    return make_result(p);  // TODO
}

// ============================================================================
// OPTIONAL OPERATIONS — torus and sample operations
// ============================================================================

Polynomial sr_torus_mod_reduce(const Polynomial& p, double /*c*/) {
    return make_result(p);  // TODO
}

std::vector<uint64_t> sr_sample_extract(const SRPArray& /*rlwe*/, uint64_t lwe_dim) {
    return std::vector<uint64_t>(lwe_dim + 1, 0);  // TODO
}

// ============================================================================
// GADGETS — Polynomial level
// ============================================================================

Polynomial sr_automorph_eval(const Polynomial& x, uint64_t k) {
    // The permutation is modulus-independent, but the niobium-compiler
    // replay parser expects every sr_* line to carry a modulus token
    // (`morph2 dest src k modulus`). With no modulus available at this
    // overload, emit the COPY_MODULUS sentinel so the line parses cleanly;
    // `remember_modulus` already no-ops on COPY_MODULUS so no spurious
    // address-to-modulus binding gets made. Prefer the 3-arg overload when
    // the residue's modulus is known — sentinel-modulus outputs violate the
    // transport trace-modulus contract (see copy_residue).
    constexpr uint64_t kCopyModulus = 0xFFFFFFFFFFFFFFFFULL;
    auto result = make_result(x);
    {
        auto inst = ir(FH_SR_AUTOMORPH_EVAL, result.impl()->address, x.impl()->address);
        inst.k = k;
        inst.modulus = midx(kCopyModulus);
        emit(inst);
    }
    return result;
}

Polynomial sr_automorph_eval(const Polynomial& x, uint64_t k, uint64_t q) {
    // Same emission as the 2-arg overload — the sentinel modulus token is
    // the canonical morph form (matches niobium-compiler's
    // sr_automorph_eval, which emits COPY_MODULUS: the permutation doesn't
    // depend on the modulus). `q` lands in the address→modulus metadata
    // only, so captured output shapes carry the real modulus the transport
    // replay's probe serialization requires.
    constexpr uint64_t kCopyModulus = 0xFFFFFFFFFFFFFFFFULL;
    auto result = make_result(x);
    {
        auto inst = ir(FH_SR_AUTOMORPH_EVAL, result.impl()->address, x.impl()->address);
        inst.k = k;
        inst.modulus = midx(kCopyModulus);
        emit(inst);
    }
    remember_modulus(x.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    return result;
}

Polynomial sr_automorph_coeff(const Polynomial& x, uint64_t k, uint64_t q) {
    auto result = make_result(x, Format::Coefficient);
    // Bind both addresses so the captured output shape carries the real
    // modulus (transport trace-modulus contract; see copy_residue).
    remember_modulus(x.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    {
        auto inst = ir(FH_SR_AUTOMORPH_COEFF, result.impl()->address, x.impl()->address);
        inst.k = k;
        inst.modulus = midx(q);
        emit(inst);
    }
    return result;
}

Polynomial sr_rot_automorph_coeff(const Polynomial& x, uint64_t offset, uint64_t q) {
    auto result = make_result(x, Format::Coefficient);
    remember_modulus(x.impl()->address, q);
    remember_modulus(result.impl()->address, q);
    {
        auto inst = ir(FH_SR_ROT_AUTOMORPH_COEFF, result.impl()->address, x.impl()->address);
        inst.offset = offset;
        inst.modulus = midx(q);
        emit(inst);
    }
    return result;
}

SRPArray sr_batch_ft(const SRPArray& x) {
    SRPArray y(x.length());
    for (size_t i = 0; i < x.length(); ++i)
        y[i] = sr_ft(x[i]);
    return y;
}

SRPArray sr_batch_ift(const SRPArray& x) {
    SRPArray y(x.length());
    for (size_t i = 0; i < x.length(); ++i)
        y[i] = sr_ift(x[i]);
    return y;
}

// ============================================================================
// GADGETS — Multi-Residue basic arithmetic
// ============================================================================

MRP mr_addp(const MRP& x, const MRP& y) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_addp(x[q], y[q], q);
    return z;
}

MRP mr_subp(const MRP& x, const MRP& y) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_subp(x[q], y[q], q);
    return z;
}

MRP mr_mulp(const MRP& x, const MRP& y) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_mulp(x[q], y[q], q);
    return z;
}

MRP mr_mulps(const MRP& x, const MRS& s) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_mulps(x[q], s[q], q);
    return z;
}

MRP mr_addps(const MRP& x, const MRS& s) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_addps(x[q], s[q], q);
    return z;
}

MRP mr_subps(const MRP& x, const MRS& s) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_subps(x[q], s[q], q);
    return z;
}

MRP mr_ntt(const MRP& x) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_ntt(x[q], q);
    return z;
}

MRP mr_intt(const MRP& x) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_intt(x[q], q);
    return z;
}

// Records one sr_ntt or sr_intt per residue, omegas[i] belonging to
// x.base()[i]. Callers validate every root first, so a rejected call leaves
// the trace as it was.
static MRP record_mr_ntt(FhOpcode op, const MRP& x, const std::vector<uint64_t>& omegas) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (size_t i = 0; i < base.size(); ++i)
        z[base[i]] = record_ntt(op, x[base[i]], base[i], omegas[i]);
    return z;
}

MRP mr_ntt_with_roots(const MRP& x, const std::vector<uint64_t>& omegas) {
    require_ntt_roots("mr_ntt_with_roots", x, omegas);
    return record_mr_ntt(FH_SR_NTT, x, omegas);
}

MRP mr_intt_with_roots(const MRP& x, const std::vector<uint64_t>& omegas) {
    require_ntt_roots("mr_intt_with_roots", x, omegas);
    return record_mr_ntt(FH_SR_INTT, x, omegas);
}

MRP mr_automorph_eval(const MRP& x, uint64_t k) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_automorph_eval(x[q], k, q);
    return z;
}

MRP mr_rot_automorph_coeff(const MRP& x, uint64_t offset) {
    const auto& base = x.base();
    MRP z(base, x[base[0]].ring_dimension());
    for (auto q : base) z[q] = sr_rot_automorph_coeff(x[q], offset, q);
    return z;
}

MRP mr_zeros(const ModuliBase& target_base, uint64_t ring_dim) {
    return MRP(target_base, ring_dim);
}

// ============================================================================
// GADGETS — MRP residue manipulation
// ============================================================================

MRP mr_append_srp(const MRP& x, const Polynomial& a, uint64_t q_a) {
    ModuliBase new_base = x.base();
    new_base.push_back(q_a);
    auto impl = std::make_shared<MRPImpl>();
    impl->base_ = new_base;
    impl->ring_dim_ = a.ring_dimension();
    for (auto q : x.base()) impl->residues_[q] = x[q];
    impl->residues_[q_a] = a;
    return MRP(impl);
}

MRP mr_union(const MRP& x, const MRP& y) {
    ModuliBase new_base = x.base();
    for (auto q : y.base()) new_base.push_back(q);
    auto impl = std::make_shared<MRPImpl>();
    impl->base_ = new_base;
    impl->ring_dim_ = x.impl()->ring_dim_;
    for (auto q : x.base()) impl->residues_[q] = x[q];
    for (auto q : y.base()) impl->residues_[q] = y[q];
    return MRP(impl);
}

MRP mr_subset(const MRP& x, const ModuliBase& subbase) {
    auto impl = std::make_shared<MRPImpl>();
    impl->base_ = subbase;
    impl->ring_dim_ = x.impl()->ring_dim_;
    for (auto q : subbase) impl->residues_[q] = x[q];
    return MRP(impl);
}

// ============================================================================
// GADGETS — Fast Base Conversion and CKKS Rescale
// ============================================================================
//
// Ported from the canonical niobium-compiler implementation
// (niobium-compiler/src/FhetchApi.cpp). The original libnbfhetch stub here
// emitted `sr_mulps(x[q], 1, p)` + `sr_addp` per (q, p) pair — a placeholder
// that produced sum_q(x[q] mod p) instead of the CRT-correct
// sum_i((x[q_i] * q_hat[i]) mod q_i) * q_star[i,p] mod p, and lacked
// pass-through for shared primes. Two adaptations from the canonical
// generator-based source:
//   1. `mod_arith::*` helpers don't ship with libnbfhetch; inlined below.
//   2. The simulator (fhetch_sim/simulator.cpp) has no SR_SWITCHMODULUS
//      opcode, so center_mod_q_into_p is lowered into 3 sr_* ops
//      (shift/rebase/unshift) using the available primitives.

namespace {

// Modular multiplication via __uint128_t — required because primes are ~60 bits.
inline uint64_t mulmod_u64(uint64_t a, uint64_t b, uint64_t m) {
    return static_cast<uint64_t>((static_cast<__uint128_t>(a) * b) % m);
}

// Modular exponentiation. Used by modinv_prime for Fermat's little theorem.
inline uint64_t powmod_u64(uint64_t a, uint64_t e, uint64_t m) {
    uint64_t r = 1U % m;
    a %= m;
    while (e > 0U) {
        if ((e & 1U) != 0U) r = mulmod_u64(r, a, m);
        a = mulmod_u64(a, a, m);
        e >>= 1U;
    }
    return r;
}

// Modular inverse of a mod prime p, via Fermat: a^(p-2) mod p. Caller
// guarantees p is prime and gcd(a, p) == 1.
inline uint64_t modinv_prime(uint64_t a, uint64_t p) {
    return powmod_u64(a % p, p - 2U, p);
}

// Product of every prime in `base` reduced mod `m`. Replaces
// niobium-compiler's mod_arith::prod_mod.
inline uint64_t prod_mod(const ModuliBase& base, uint64_t m) {
    uint64_t r = 1U % m;
    for (uint64_t q : base) r = mulmod_u64(r, q % m, m);
    return r;
}

// Product of every prime in `base` except `base[skip]`, reduced mod `m`.
// Replaces niobium-compiler's mod_arith::prod_mod_skip_index.
inline uint64_t prod_mod_skip_index(const ModuliBase& base, size_t skip, uint64_t m) {
    uint64_t r = 1U % m;
    for (size_t i = 0; i < base.size(); ++i) {
        if (i == skip) continue;
        r = mulmod_u64(r, base[i] % m, m);
    }
    return r;
}

// q_hat[i] = (Q/q_i)^{-1} mod q_i, where Q = prod(source_base).
std::vector<uint64_t> q_hat_inv_mod_q(const ModuliBase& source_base) {
    std::vector<uint64_t> q_hat(source_base.size());
    for (size_t i = 0; i < source_base.size(); ++i) {
        const uint64_t q_i = source_base[i];
        const uint64_t Q_div_qi_mod_qi = prod_mod_skip_index(source_base, i, q_i);
        q_hat[i] = modinv_prime(Q_div_qi_mod_qi, q_i);
    }
    return q_hat;
}

// q_star[i] = (Q/q_i) mod target_p, one entry per source prime.
std::vector<uint64_t> q_hat_mod_p(const ModuliBase& source_base, uint64_t target_p) {
    std::vector<uint64_t> q_star(source_base.size());
    for (size_t i = 0; i < source_base.size(); ++i) {
        q_star[i] = prod_mod_skip_index(source_base, i, target_p);
    }
    return q_star;
}

// scaled[i] = (x[q_i] * q_hat[i]) mod q_i. Emits one sr_mulps per source prime.
std::vector<Polynomial> prescale_by_q_hat(const MRP& x, const std::vector<uint64_t>& q_hat) {
    const ModuliBase& source_base = x.base();
    std::vector<Polynomial> scaled;
    scaled.reserve(source_base.size());
    for (size_t i = 0; i < source_base.size(); ++i) {
        scaled.push_back(sr_mulps(x[source_base[i]], Scalar::from_int(q_hat[i]), source_base[i]));
    }
    return scaled;
}

// Center scaled_i mod q_i (signed-preserving) and rebase to mod target_p.
//
// Emits, in SSA form (each op writes a fresh result and reads the previous
// op's result, so every trace address is defined exactly once), one of:
//   ThreeOp (default): addi / muli(imm=1) / addi  — shift / rebase / unshift.
//   FourOp:            muli(imm=1) / addi / muli(imm=1) / addi  — the same
//     three ops prefixed by a LEADING IDENTITY multiply so the chain forms the
//     canonical muli/addi/muli/addi quadruple.
// The leading identity exists ONLY for FourOp's hardware path: the hardware
// replay driver (fhetch_driver) recognizes that exact quadruple STRUCTURALLY
// (def-use chained, immediates fully determined by (q_i, target_p),
// intermediates consumed only by the chain) and substitutes a single
// SwitchModulus pseudo-op whose immediates are recomputed for the active data
// format — under --niobium_hw the Montgomery variant (R^2 mod p / -R*halfQ mod p).
// The in-process simulator never does that substitution, so ThreeOp drops the
// identity (it is a no-op multiply: both shapes lower to the identical value and
// replay bit-for-bit the same). The recorded immediates are ordinary-form either
// way — client traces are always ordinary-form; hardware-izing happens
// driver-side. No marker comment is needed or emitted.
//
// The immediates cannot be baked Montgomery-form client-side: the same
// trace replays in BOTH modes (ordinary replay would see spurious R
// factors), and under --niobium_hw the driver blanket-converts every
// muli/addi immediate at codegen, which would double-encode pre-converted
// ones. The cross-modulus rebase step additionally has no constant
// immediates valid under both interpretations ((v*R mod q) mod p is not
// linear in v mod p), so per-mode substitution at replay is required.
//
// Ordinary semantics (muli-by-1 is an identity kept for the recognizable
// shape):
//   shifted   = (scaled + halfQ_i)   mod q_i
//   rebased   = shifted              mod target_p
//   unshifted = (rebased + (-halfQ_i mod p)) mod p
// For scaled in [0, halfQ]:    unshifted = scaled mod p              (centered >= 0)
// For scaled in (halfQ, q_i):  unshifted = (scaled - q_i) mod p      (centered < 0)
Polynomial center_mod_q_into_p(const Polynomial& scaled_i, uint64_t q_i, uint64_t target_p,
                               FbcCenterShape shape) {
    // Ordinary-form immediates, spelled inline: the client never computes
    // Montgomery constants — the replay driver owns the hardware transform
    // and recomputes these per replay mode when it substitutes the block.
    const uint64_t half_q = (q_i - 1U) / 2U;
    const uint64_t x = half_q % target_p;
    const uint64_t neg_half = (x == 0U) ? 0U : target_p - x;
    // Three ops: shift (mod q_i) / rebase (cross-prime, the imm=1 multiply is the
    // SwitchModulus placeholder the sim has no opcode for) / unshift (mod p).
    //   shifted   = (scaled_i + halfQ_i)         mod q_i
    //   rebased   = shifted                      mod target_p
    //   unshifted = (rebased + (-halfQ_i mod p)) mod p
    // FourOp additionally prefixes a leading `sr_mulps imm=1` IDENTITY on scaled_i so
    // the chain forms the muli/addi/muli/addi quadruple the hardware replay driver
    // (fhetch_driver) recognizes (def-use chained, immediates fully determined by
    // (q_i, target_p)) and substitutes with a single SwitchModulus — under
    // --niobium_hw the Montgomery variant (R^2 mod p / -R*halfQ mod p). The identity
    // is a no-op (multiply by 1), so both shapes lower to the identical value and
    // replay bit-for-bit the same; FourOp exists ONLY to be recognizable on the
    // hardware replay path. (The immediates cannot be baked Montgomery-form
    // client-side: the same trace replays in both modes, and the cross-modulus rebase
    // has no constant valid under both interpretations, so per-mode substitution at
    // replay is required.)
    const Polynomial shift_in =
        (shape == FbcCenterShape::FourOp) ? sr_mulps(scaled_i, Scalar::from_int(1), q_i) : scaled_i;
    auto shifted = sr_addps(shift_in, Scalar::from_int(half_q), q_i);
    auto rebased = sr_mulps(shifted, Scalar::from_int(1), target_p);
    return sr_addps(rebased, Scalar::from_int(neg_half), target_p);
}

// One term of the FBC sum at target prime p:
//   Standard:     (scaled[i] mod p) * q_star[i] mod p
//   ReducedNoise: (center_qi(scaled[i]) mod p) * q_star[i] mod p
Polynomial fbc_term(const Polynomial& scaled_i, uint64_t q_i, uint64_t target_p,
                    uint64_t q_star_i, FbcVariant variant, FbcCenterShape shape) {
    Polynomial coeff = scaled_i;
    if (variant == FbcVariant::ReducedNoise) {
        coeff = center_mod_q_into_p(scaled_i, q_i, target_p, shape);
    }
    return sr_mulps(coeff, Scalar::from_int(q_star_i), target_p);
}

// y[p] = sum_i fbc_term_i (mod p). Seeds with term 0 so the first write is a
// real instruction (avoids leaving an add-against-zero seed for DCE to elide).
Polynomial sum_fbc_terms(const std::vector<Polynomial>& scaled, const ModuliBase& source_base,
                         uint64_t target_p, const std::vector<uint64_t>& q_star,
                         FbcVariant variant, FbcCenterShape shape) {
    Polynomial acc = fbc_term(scaled[0], source_base[0], target_p, q_star[0], variant, shape);
    for (size_t i = 1; i < source_base.size(); ++i) {
        Polynomial term = fbc_term(scaled[i], source_base[i], target_p, q_star[i], variant, shape);
        acc = sr_addp(acc, term, target_p);
    }
    return acc;
}

// Pass-through copy via sr_addps with imm=0 and the COPY_SENTINEL modulus
// (0xFFFF...FF). The sentinel in the op token is a hardware contract — the
// compiler reserves modulus-table index 0 for it (Frontend/llvm/Memory.h
// ModulusTable::COPY_MODULUS_INDEX) and lowers ADDI imm=0 at m[0] as a
// register copy rather than a modular add — so it must stay in the trace.
//
// The address→modulus METADATA still needs the residue's real modulus `p`:
// captured output shapes feed the replay-bridge templates and the replay
// outputs index, and a sentinel-only output cannot be probe-serialized by
// nbcc_fhetch_replay ("SetValues(): Parameter mismatch" between the
// synthetic-CC template prime and the computed modulus). remember_modulus
// upgrades the emission's sentinel binding to `p` without touching the op.
Polynomial copy_residue(const Polynomial& src, uint64_t p) {
    auto z = sr_addps(src, Scalar::from_int(0), /*q=*/0xFFFFFFFFFFFFFFFFULL);
    remember_modulus(z.impl()->address, p);
    return z;
}

// target_base = source_base \ rescale_base, preserving source_base order.
ModuliBase target_after_rescale(const ModuliBase& source_base, const ModuliBase& rescale_base) {
    const std::unordered_set<uint64_t> rescale_set(rescale_base.begin(), rescale_base.end());
    ModuliBase target_base;
    target_base.reserve(source_base.size());
    for (uint64_t q : source_base) {
        if (rescale_set.find(q) == rescale_set.end()) target_base.push_back(q);
    }
    return target_base;
}

// P_inv[i] = (prod(rescale_base))^{-1} mod target_base[i].
std::vector<uint64_t> P_inv_mod_q(const ModuliBase& rescale_base, const ModuliBase& target_base) {
    std::vector<uint64_t> P_inv(target_base.size());
    for (size_t i = 0; i < target_base.size(); ++i) {
        const uint64_t q = target_base[i];
        P_inv[i] = modinv_prime(prod_mod(rescale_base, q), q);
    }
    return P_inv;
}

// z[q] = (x[q] - y[q]) * P_inv (mod q).
Polynomial rescale_residue(const Polynomial& x_q, const Polynomial& y_q, uint64_t q,
                           uint64_t P_inv_q) {
    Polynomial diff = sr_subp(x_q, y_q, q);
    return sr_mulps(diff, Scalar::from_int(P_inv_q), q);
}

}  // namespace

// Approximate fast base conversion. Math:
//   q_hat   = (Q/q_i)^{-1} mod q_i              for each source prime q_i
//   scaled  = x[q_i] * q_hat[i]   (mod q_i)     for each i
//   for each target prime p:
//     if p in source_base:  y[p] = copy(x[p])              (pass-through)
//     else:                 y[p] = sum_i fbc_term_i(p)     (mod p)
//
// Source primes that overlap the target are passed through unchanged. The FBC
// sum at those primes would otherwise mix x[p] with noise from j != p,
// breaking dig_decomp's invariant that the lifted value equals the original
// at the digit's own primes.
//
// Reference: Cheon-Han-Kim-Kim-Song SAC 2018 §4.1 (BasisExtension).
MRP fast_base_convert(const MRP& x, const ModuliBase& target_base, FbcVariant variant,
                      FbcCenterShape shape) {
    const ModuliBase& source_base = x.base();
    std::vector<std::pair<Polynomial, uint64_t>> pairs;
    pairs.reserve(target_base.size());

    if (source_base.empty()) {
        for (uint64_t p : target_base) {
            pairs.emplace_back(Polynomial::zeros(x.impl()->ring_dim_), p);
        }
        return MRP::from_pairs(pairs);
    }

    const auto q_hat = q_hat_inv_mod_q(source_base);
    const auto scaled = prescale_by_q_hat(x, q_hat);

    const std::unordered_set<uint64_t> source_set(source_base.begin(), source_base.end());
    for (uint64_t p : target_base) {
        if (source_set.find(p) != source_set.end()) {
            pairs.emplace_back(copy_residue(x[p], p), p);
            continue;
        }
        const auto q_star = q_hat_mod_p(source_base, p);
        pairs.emplace_back(sum_fbc_terms(scaled, source_base, p, q_star, variant, shape), p);
    }
    return MRP::from_pairs(pairs);
}

// 3-arg overload defaults the center shape to ThreeOp (the simulator-native lean
// lowering); pass FourOp explicitly for a hardware-recognizable trace.
MRP fast_base_convert(const MRP& x, const ModuliBase& target_base, FbcVariant variant) {
    return fast_base_convert(x, target_base, variant, FbcCenterShape::ThreeOp);
}

// 2-arg overload defaults to ReducedNoise — the variant that matches the
// niobium-instrumented OpenFHE built with WITH_REDUCED_NOISE=ON — and ThreeOp.
MRP fast_base_convert(const MRP& x, const ModuliBase& target_base) {
    return fast_base_convert(x, target_base, FbcVariant::ReducedNoise, FbcCenterShape::ThreeOp);
}

// Approximate mod-down (CKKS rescale). Math:
//   target_base = x.base() \ rescale_base
//   y           = fast_base_convert(x|_rescale_base, target_base)
//   z[q]        = (x[q] - y[q]) * (P^{-1} mod q)   (mod q)   for q in target
// where P = prod(rescale_base).
//
// Reference: Cheon-Han-Kim-Kim-Song SAC 2018 §4.2 (ModulusReduction). Same
// algorithm as lbcrypto::DCRTPolyImpl::ApproxModDown.
MRP rescale_fbc(const MRP& x, const ModuliBase& rescale_base, FbcVariant variant,
                FbcCenterShape shape) {
    assert(!rescale_base.empty() && "rescale_base must be non-empty");
    const ModuliBase target_base = target_after_rescale(x.base(), rescale_base);
    assert(target_base.size() < x.base().size() &&
           "rescale_base must be a proper subset of x.base()");

    const MRP x_rescale = mr_subset(x, rescale_base);
    const MRP y = fast_base_convert(x_rescale, target_base, variant, shape);
    const auto P_inv = P_inv_mod_q(rescale_base, target_base);

    std::vector<std::pair<Polynomial, uint64_t>> pairs;
    pairs.reserve(target_base.size());
    for (size_t i = 0; i < target_base.size(); ++i) {
        const uint64_t q = target_base[i];
        pairs.emplace_back(rescale_residue(x[q], y[q], q, P_inv[i]), q);
    }
    return MRP::from_pairs(pairs);
}

// 3-arg overload defaults the center shape to ThreeOp (lean); pass FourOp for a
// hardware-recognizable trace.
MRP rescale_fbc(const MRP& x, const ModuliBase& rescale_base, FbcVariant variant) {
    return rescale_fbc(x, rescale_base, variant, FbcCenterShape::ThreeOp);
}

// 2-arg overload — same ReducedNoise default rationale as fast_base_convert, ThreeOp.
MRP rescale_fbc(const MRP& x, const ModuliBase& rescale_base) {
    return rescale_fbc(x, rescale_base, FbcVariant::ReducedNoise, FbcCenterShape::ThreeOp);
}

// ============================================================================
// GADGETS — MRP Array operations
// ============================================================================

MRP mrpa_dotproduct(const MRPArray& x, const MRPArray& y) {
    assert(x.length() == y.length() && x.length() > 0);
    MRP z = mr_mulp(x[0], y[0]);
    for (size_t i = 1; i < x.length(); ++i) {
        MRP temp = mr_mulp(x[i], y[i]);
        z = mr_addp(z, temp);
    }
    return z;
}

// ============================================================================
// GADGETS — Decomposition
// ============================================================================

MRPArray dig_decomp(const MRP& x,
                     const std::vector<ModuliBase>& digit_bases,
                     const ModuliBase& p_base, FbcCenterShape shape) {
    ModuliBase target_base = x.base();
    for (auto p : p_base) target_base.push_back(p);
    size_t d = digit_bases.size();
    MRPArray z(d);
    for (size_t i = 0; i < d; ++i) {
        MRP temp = mr_subset(x, digit_bases[i]);
        z[i] = fast_base_convert(temp, target_base, FbcVariant::ReducedNoise, shape);
    }
    return z;
}

// Default center shape = ThreeOp (lean).
MRPArray dig_decomp(const MRP& x,
                     const std::vector<ModuliBase>& digit_bases,
                     const ModuliBase& p_base) {
    return dig_decomp(x, digit_bases, p_base, FbcCenterShape::ThreeOp);
}

SRPArray gadget_decomp(const Polynomial& x, uint64_t /*base*/, uint64_t n_levels) {
    SRPArray z(n_levels);
    for (size_t i = 0; i < n_levels; ++i) z[i] = make_result(x);
    return z;  // TODO: full implementation needs shift instructions
}

SRPArray gadget_decomp_pow2(const Polynomial& x, uint64_t /*log_base*/, uint64_t n_levels) {
    SRPArray z(n_levels);
    for (size_t i = 0; i < n_levels; ++i) z[i] = make_result(x);
    return z;  // TODO
}

// ============================================================================
// GADGETS — GSW/RLWE External Product
// ============================================================================

SRPArray gsw_rlwe_ext_prod(const SRPArray& gsw,
                           const SRPArray& rlwe_in,
                           uint64_t l, uint64_t base) {
    SRPArray decomp0 = gadget_decomp(rlwe_in[0], base, l);
    SRPArray decomp1 = gadget_decomp(rlwe_in[1], base, l);
    SRPArray decomp0_ft = sr_batch_ft(decomp0);
    SRPArray decomp1_ft = sr_batch_ft(decomp1);

    Polynomial r0 = Polynomial::zeros_ni(rlwe_in[0].ring_dimension());
    Polynomial r1 = Polynomial::zeros_ni(rlwe_in[0].ring_dimension());

    for (size_t level = 0; level < l; ++level) {
        r0 = sr_addp_ni(r0, sr_mulp_ni(decomp0_ft[level], gsw[4 * level]));
        r0 = sr_addp_ni(r0, sr_mulp_ni(decomp1_ft[level], gsw[(4 * level) + 1]));
        r1 = sr_addp_ni(r1, sr_mulp_ni(decomp0_ft[level], gsw[(4 * level) + 2]));
        r1 = sr_addp_ni(r1, sr_mulp_ni(decomp1_ft[level], gsw[(4 * level) + 3]));
    }

    r0 = sr_ift(r0);
    r1 = sr_ift(r1);

    SRPArray result(2);
    result[0] = r0;
    result[1] = r1;
    return result;
}

// ============================================================================
// CKKS Bootstrapping
// ============================================================================

MRPArray ckks_bootstrap(const MRPArray& ct_in, const MRPArray& /*aux_data*/) {
    // TODO: Full CKKS bootstrapping circuit
    return ct_in;
}

// ============================================================================
// FILE I/O — JSON
// ============================================================================

bool save_polynomial_json(const Polynomial& p, const std::filesystem::path& file) {
    if (!p.is_valid()) return false;
    std::ofstream out(file);
    if (!out) return false;
    auto* impl = p.impl();
    if (!impl) return false;
    // Hand-rolled to keep nlohmann/json out of this TU; schema is a
    // {"values":[...]} object that downstream readers can walk.
    out << "{\"ring_dim\":" << impl->ring_dim
        << ",\"format\":" << static_cast<int>(impl->fmt)
        << ",\"number_type\":" << static_cast<int>(impl->ntype)
        << ",\"values\":[";
    if (impl->ntype == NumberType::Integer) {
        for (size_t i = 0; i < impl->int_data.size(); ++i) {
            if (i > 0) out << ',';
            out << impl->int_data[i];
        }
    } else {
        for (size_t i = 0; i < impl->fp_data.size(); ++i) {
            if (i > 0) out << ',';
            out << impl->fp_data[i];
        }
    }
    out << "]}";
    return out.good();
}

bool load_polynomial_json(Polynomial& /*p*/, const std::filesystem::path& /*file*/) {
    return false;
}

bool save_mrp_json(const MRP& /*m*/, const std::filesystem::path& /*file*/) {
    return false;
}

bool load_mrp_json(MRP& /*m*/, const std::filesystem::path& /*file*/) {
    return false;
}

bool save_mrp_array_json(const MRPArray& /*arr*/, const std::filesystem::path& /*file*/) {
    return false;
}

bool load_mrp_array_json(MRPArray& /*arr*/, const std::filesystem::path& /*file*/) {
    return false;
}

}  // namespace niobium::fhetch

// ============================================================================
// Internal: sync tagged inputs/outputs to the Compiler so replay() can find
// them. Called from Compiler::replay() before populating the simulator.
// ============================================================================

namespace niobium::detail {

uintptr_t polynomial_address(const niobium::fhetch::Polynomial& p) {
    return p.impl() ? p.impl()->address : static_cast<uintptr_t>(-1);
}

// One-shot latch for sync_fhetch_state_to_compiler(): both stop() and
// replay() call it, and a second pass would append duplicate elements to
// the same captured records (find_or_create_record dedupes records by
// name, not elements) — doubling every registry-tagged input in memory.
// Re-armed whenever the registries are reset for a new recording cycle.
static bool g_synced_since_reset = false;

void rearm_fhetch_sync() noexcept {
    g_synced_since_reset = false;
}

// Drops TU-static recording state Compiler::reset can't reach; first-write-wins
// on address_modulus_map otherwise leaks moduli across resets.
void clear_recording_registries() noexcept {
    niobium::fhetch::address_modulus_map().clear();
    g_synced_since_reset = false;
}

void sync_fhetch_state_to_compiler() {
    if (g_synced_since_reset) return;
    g_synced_since_reset = true;

    using namespace niobium::fhetch;
    auto& cc = niobium::compiler();
    const auto& mod_map = address_modulus_map();

    auto data_or_zeros = [](const Polynomial& p) {
        if (!p.impl()->int_data.empty()) return p.impl()->int_data;
        return std::vector<uint64_t>(p.ring_dimension(), 0);
    };

    // ---- Inputs ----
    for (const auto& e : input_registry()) {
        switch (e.kind) {
        case InputEntry::POLY: {
            if (!e.poly.is_valid()) break;
            auto it = mod_map.find(e.poly.impl()->address);
            if (it == mod_map.end()) break;  // never used in a modulus-bearing op
            cc.store_input_element(e.name, niobium::CapturedKind::SRP,
                                   /*starts_new_element=*/false,
                                   e.poly.impl()->address, it->second,
                                   data_or_zeros(e.poly));
            break;
        }
        case InputEntry::MRP_KIND:
            if (e.mrp.is_valid()) {
                for (auto q : e.mrp.base()) {
                    const auto& res = e.mrp[q];
                    if (!res.is_valid()) continue;
                    cc.store_input_element(e.name, niobium::CapturedKind::MRP,
                                           /*starts_new_element=*/false,
                                           res.impl()->address, q,
                                           data_or_zeros(res));
                }
            }
            break;
        case InputEntry::MRPA:
            if (e.mrpa.is_valid()) {
                for (size_t i = 0; i < e.mrpa.length(); ++i) {
                    const auto& m = e.mrpa[i];
                    bool first = true;
                    for (auto q : m.base()) {
                        const auto& res = m[q];
                        if (!res.is_valid()) continue;
                        cc.store_input_element(e.name, niobium::CapturedKind::MRPArray,
                                               /*starts_new_element=*/first,
                                               res.impl()->address, q,
                                               data_or_zeros(res));
                        first = false;
                    }
                }
            }
            break;
        case InputEntry::SRPA:
            if (e.srpa.is_valid()) {
                for (size_t i = 0; i < e.srpa.length(); ++i) {
                    const auto& p = e.srpa[i];
                    if (!p.is_valid()) continue;
                    auto it = mod_map.find(p.impl()->address);
                    if (it == mod_map.end()) continue;
                    cc.store_input_element(e.name, niobium::CapturedKind::SRPArray,
                                           /*starts_new_element=*/true,
                                           p.impl()->address, it->second,
                                           data_or_zeros(p));
                }
            }
            break;
        }
        // After the switch: an input with no modulus-bearing residue has no
        // record, and set_input_fixed leaves it so.
        if (e.scope == InputScope::Fixed) cc.set_input_fixed(e.name);
    }

    // ---- Outputs ----
    // Outputs without a known modulus still get recorded (modulus=0) so
    // downstream consumers can at least emit a template.
    auto modulus_for = [&](const Polynomial& p) -> uint64_t {
        auto it = mod_map.find(p.impl()->address);
        return (it == mod_map.end()) ? 0 : it->second;
    };

    for (const auto& e : probe_registry()) {
        switch (e.kind) {
        case ProbeEntry::POLY:
            if (e.poly.is_valid()) {
                cc.store_output_probe(e.name, niobium::CapturedKind::SRP,
                                        /*starts_new_element=*/false,
                                        e.poly.impl()->address, modulus_for(e.poly));
            }
            break;
        case ProbeEntry::MRP_KIND:
            if (e.mrp.is_valid()) {
                for (auto q : e.mrp.base()) {
                    cc.store_output_probe(e.name, niobium::CapturedKind::MRP,
                                            /*starts_new_element=*/false,
                                            e.mrp[q].impl()->address, q);
                }
            }
            break;
        case ProbeEntry::MRPA:
            if (e.mrpa.is_valid()) {
                for (size_t i = 0; i < e.mrpa.length(); ++i) {
                    const auto& m = e.mrpa[i];
                    bool first = true;
                    for (auto q : m.base()) {
                        cc.store_output_probe(e.name, niobium::CapturedKind::MRPArray,
                                                /*starts_new_element=*/first,
                                                m[q].impl()->address, q);
                        first = false;
                    }
                }
            }
            break;
        case ProbeEntry::SRPA:
            if (e.srpa.is_valid()) {
                for (size_t i = 0; i < e.srpa.length(); ++i) {
                    const auto& p = e.srpa[i];
                    if (!p.is_valid()) continue;
                    cc.store_output_probe(e.name, niobium::CapturedKind::SRPArray,
                                            /*starts_new_element=*/true,
                                            p.impl()->address, modulus_for(p));
                }
            }
            break;
        }
    }
}

}  // namespace niobium::detail
