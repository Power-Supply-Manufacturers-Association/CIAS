#pragma once

// CiasCircuitConverter — converts a CIAS circuit to a circuit simulator's netlist format.
//
// Supported targets:
//   Ngspice / Ltspice — PEAS-atom rendering (resistor / capacitor / magnetic / semiconductor /
//                       analog / timeBase / behavioral discriminators). The timeBase atoms
//                       (TDAS oscillator/timer/latch, PEAS-RFC 0001 §7) and the AAS sampleHold
//                       emit one canonical template each: fixed oscillators / astable timers as
//                       native PULSE/SIN(E) sources, VCOs as a phase-accumulator (clamped
//                       B-current into 1 F + floor()-wrap shaping B-source), latches and
//                       monostable timers as self-holding B-source state nodes with 1 ns RCs,
//                       sample/holds as ideal switch + 1 nF hold cap + E-buffer.
//                       The behavioral coupledInductors nature (N-winding inductance matrix)
//                       lowers to one L card per winding + pairwise K cards with
//                       k_ij = M_ij/sqrt(L_ii*L_jj); matrix validation is strict (square,
//                       symmetric within 1e-9 relative, diagonal > 0, |k| <= 1 — throws
//                       std::invalid_argument, never clamps).
//                       The two dialects differ in:
//                       behavioral ternary ((c)?(a):(b) vs if(c,a,b)), flux/charge realization
//                       (B+ddt()+sense vs native Flux=/Q= attributes), Chan core (closed-form
//                       B-H behavioral model vs native Hc/Bs/Br inductor), K-coefficient cap
//                       (ngspice cannot solve k==1), switch model params (Von/Voff vs Vt/Vh),
//                       and pwl()->table() rewriting in controlled sources.
//   NL5, Simba, Plecs — throw "not yet implemented" (stubs for future backends).
//
// Input: a CIAS circuit whose components are PEAS documents (inline) — the LTspice-extraction
// passthrough (`ltspice_declaration` / `spice_params`) was removed: those shapes are illegal
// against CIAS.json and live on only as an internal format of the Heimdall extraction pipeline.
//
// Node resolution: via the brick's connections graph (a net exposed at a port takes the port
// name; a net at TWO ports is an error). No silent fallbacks: unknown discriminator, unknown
// pin name, unwired required value, or missing behavioral parameters throw.

#include "CiasConverter.hpp"
#include <stdexcept>
#include <string>
#include <memory>
#include <vector>

namespace CIAS {

enum class CircuitSimulator { Ngspice, Ltspice, NL5, Simba, Plecs };

// Typed conversion error: callers decide on `reason` (and read `field`, the document path that is
// missing or invalid), never on the message text, which is for people.
enum class CiasConversionReason { MissingField, InvalidValue };

class CiasConversionError : public std::runtime_error {
public:
    CiasConversionError(CiasConversionReason reason, std::string field, const std::string& message)
        : std::runtime_error(message), reason_(reason), field_(std::move(field)) {}
    CiasConversionReason reason() const noexcept { return reason_; }
    const std::string& field() const noexcept { return field_; }

private:
    CiasConversionReason reason_;
    std::string field_;
};

// Internal SPICE dialect — kept for the emit_peas_cards dispatch.
enum class SpiceDialect { Ngspice, Ltspice };

class CiasCircuitConverter {
public:
    explicit CiasCircuitConverter(CircuitSimulator target = CircuitSimulator::Ngspice);

    // Factory — returns a heap-allocated converter for the requested simulator.
    static std::shared_ptr<CiasCircuitConverter> create(CircuitSimulator target);

    // Emit ".subckt <name> <ports>\n<element cards>\n.ends <name>".
    // Ngspice/Ltspice: PEAS-atom rendering. NL5/Simba/Plecs: throws runtime_error.
    std::string to_subckt(const CiasCircuit& circuit) const;
    std::string to_subckt_json(const json& ciasJson) const;

    // Element cards only (no .subckt wrapper) — for assembler decks.
    std::string to_cards(const CiasCircuit& circuit) const;

private:
    CircuitSimulator target_;

    SpiceDialect spice_dialect() const;
    std::string emit_peas_cards(const CiasCircuit& circuit, SpiceDialect dialect) const;
};

// Backward-compatible alias — existing code using CiasToNgspiceConverter keeps compiling.
using CiasToNgspiceConverter = CiasCircuitConverter;

// Structural validator — returns human-readable problems ([] if the brick is well-formed).
// Complements the JSON-Schema (Python) validator with graph-level checks the schema cannot
// express: unique names, every pinEndpoint references a real component, every portEndpoint
// references a declared port, connections have >=2 endpoints, each component carries exactly
// one known discriminator (or a URI string).
std::vector<std::string> validate_cias_structure(const CiasCircuit& circuit);

} // namespace CIAS
