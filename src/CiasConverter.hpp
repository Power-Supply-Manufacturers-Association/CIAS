#pragma once

// CIAS circuit data structures + JSON (de)serialization.
//
// A CiasCircuit is the C++ mirror of schemas/CIAS.json: { name, ports, components,
// connections } — a SPICE .subckt analogue. Component data is either an inline PEAS
// document or a URI string into a part-data file; there are NO simulator-specific
// fields (the former LTspice-extraction shapes `spice_params` / `ltspice_declaration`
// were schema-illegal and have been removed — LTspice library extraction lives in the
// Heimdall pipeline as an internal format, see the ABT brief there).

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace CIAS {

// Typed conversion error: callers decide on `reason` (and read `field`, the document path that is
// missing or invalid), never on the message text, which is for people. Every refusal of the CIAS
// reader and emitter carries one of these reasons. (The coupledInductors matrix checks still throw
// std::invalid_argument, the type their tests assert.)
enum class CiasConversionReason {
    MissingField,             // a value the realization needs is not stated
    InvalidValue,             // a stated value is malformed or out of its legal range
    UnknownPin,               // a connection names a pin the component does not have
    UnknownDiscriminator,     // the component carries no PEAS discriminator this emitter lowers
    UnknownNature,            // a behavioral nature this emitter does not know
    UnsupportedDevice,        // a device, block or configuration with no realization here
    UnresolvedReference,      // a URI-form component not yet resolved to an inline PEAS document
    NetAtTwoPorts,            // one net exposed at two brick ports
    UnsupportedSimulator,     // a target simulator with no emitter (NL5, Simba, Plecs)
    BreakpointsNotMonotonic,  // a breakpoint table whose abscissa is not strictly ascending or whose
                              // ordinate breaks its stated monotonicity (piecewiseLinearCharge)
    VariableRangeNotStated,   // an expression-defined charge/flux nature emitted for ngspice whose record
                              // states no behavioral.variableRange (PEAS-RFC 0008): its implicit
                              // realization is scaled by the expression's maximum slope over that range
    IntegratedDriverNoGate    // a MOSFET whose SAS part.gateInterface is 'integratedDriver' (ruling 216,
                              // 2026-12-22): the gate driver is inside the package and the part has no
                              // gate pin, so no gate-driven switch (S or M element) can be emitted for it;
                              // field = manufacturerInfo.datasheetInfo.part.gateInterface
};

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

struct Port {
    std::string name;
    std::string description;
};

struct Component {
    std::string name;
    json data;
};

struct Endpoint {
    std::string component;
    std::string pin;
    std::string port;

    bool isPinEndpoint() const { return !component.empty() && !pin.empty(); }
    bool isPortEndpoint() const { return !port.empty(); }
};

struct Connection {
    std::string name;
    std::vector<Endpoint> endpoints;
};

struct CiasCircuit {
    std::string name;
    std::vector<Port> ports;
    std::vector<Component> components;
    std::vector<Connection> connections;
    // Optional brick-level data-provenance trail (CIAS.json `provenance`, ABT #479).
    // Carried OPAQUELY: nothing in this library interprets it, and to_subckt does not
    // need it — but it must survive a from_json/to_json round-trip. It did not before
    // ABT #540: the struct had no member for it, so loading and re-saving a brick
    // SILENTLY dropped the field, and 7,554 connector pin-field bricks carry it as the
    // entire assumption record for a derived artifact. A json rather than a typed
    // mirror, deliberately: an opaque passthrough cannot drift from the PEAS definition
    // CIAS $refs, whereas a typed copy would have to be kept in sync by hand.
    json provenance = nullptr;
    // Optional release of the CIAS schemas the brick conforms to (CIAS.json `schemaVersion`).
    // Carried so that loading and re-saving a brick does not drop it.
    std::optional<std::string> schemaVersion;

    static CiasCircuit from_json(const json& j);
    json to_json() const;
};

} // namespace CIAS
