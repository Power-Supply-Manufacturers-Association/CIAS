#include "CiasCircuitConverter.hpp"
#include "DimensionJson.hpp"   // PEAS::resolve_dimensional_values (json overload)
#include "PeasDiscriminators.hpp"   // generated from PEAS/schemas/peas.json (CMakeLists.txt)
#include <sstream>
#include <map>
#include <set>
#include <vector>
#include <cmath>
#include <algorithm>
#include <stdexcept>
#include <optional>
#include <array>
#include <regex>
#include <charconv>
#include <system_error>
#include <cctype>
#include <string>

namespace CIAS {

// piecewiseLinearCharge (ngspice): lag of the Norton realisation, (Rb + Rs) * Cq. The terminal current is dQ/dt
// through a first-order lag of this time constant (corner 16 THz): |i - dQ/dt| <= tau * max|d2Q/dt2|, and the
// charge delivered trails Q(v) - q0 by tau * i (at 100 A that is 1 pC, against the nC of a Coss).
// Measured (RC step 400 V / 10 ohm into the C3M0021120K table vs an ODE reference): 1e-12..1e-14 s all give
// max 0.044..0.064 V, rms 0.002..0.0045 V, the same as the 8bd6021 form: the lag is not the dominant error.
// Why 1e-14 s: the real llc deck aborts at 1e-12 s (71 us, on a body-diode node) and completes from 3e-13 s down
// to 1e-15 s; 1e-14 s sits a factor 30 below the abort and a factor 10 above the smallest value tested. It is
// also faster than 1e-13 s on the slow decks (cllc 235 s vs 250 s, pshb 18.6 s vs 23.4 s), same Vout.
constexpr double kPwlChargeTau = 1e-14;

// ohm: the resistor a 0 ohm part (or a 0 ohm winding resistance) is written as, for the simulators that take no R = 0:
// 1 uV per A, the solver's own voltage tolerance. Not smaller: the matrix holds this conductance on the same diagonal as
// the real ones, and a double keeps 16 digits. At 1e-12 ohm (1e12 S) the last digit is 1e-4 S, so each time step rounds
// the charge of a strapped capacitor, and the error adds up (PMP21274: a 1 uF supply strapped to a logic pin drifted from
// 7.6 V to 9.3 V in 25 ms). At 1e-6 ohm (1e6 S) the last digit is 1e-10 S.
constexpr double kZeroOhmRealization = 1e-6;

namespace {

std::string num(double v) {
    std::ostringstream os;
    os.precision(10);
    os << v;
    return os.str();
}

// Junction-capacitance model the model-less diode .model card uses: the SPICE depletion law
// C_j(V) = CJO / (1 - V/VJ)^M, V the forward bias, so at a reverse bias V_R it is
// C_j(V_R) = CJO / (1 + V_R/VJ)^M. VJ and M are written explicitly on the card (they are
// ngspice's own defaults, VJ = 1 V and M = 0.5, an abrupt junction), so the card does not depend
// on a simulator default and CJO is computed against the very law the simulator evaluates.
constexpr double kDiodeJunctionPotential = 1.0;   // VJ [V]
constexpr double kDiodeGradingCoefficient = 0.5;  // M  [-]

// A stated junction capacitance, with the reverse bias it is stated at (absent = not stated).
struct StatedJunctionCapacitance {
    double cj;
    std::optional<double> vr;
    std::string source;   // where it was read, for error messages
};

// Read junctionCapacitance / junctionCapacitanceVr from `block` (a datasheet electrical block or a
// diode design-requirements block). Absent capacitance = nullopt; anything present but malformed
// (not a number, C_j <= 0, V_R < 0) throws. `vrRequired` = the block's contract states V_R with
// every C_j (the SAS design requirement's dependentRequired); a missing V_R then throws too.
std::optional<StatedJunctionCapacitance> read_junction_capacitance(const json& block,
                                                                   const std::string& where,
                                                                   const std::string& comp,
                                                                   bool vrRequired) {
    auto number = [&](const char* key) -> std::optional<double> {
        if (!block.contains(key)) return std::nullopt;
        const json& v = block.at(key);
        if (!v.is_number())
            throw CiasConversionError(CiasConversionReason::InvalidValue, where + "." + key, "CiasCircuitConverter: diode '" + comp + "' " + where + "." +
                                     key + " is not a number: " + v.dump());
        return v.get<double>();
    };
    // A datasheet electrical.junctionCapacitance is a PEAS dimensionWithTolerance (SAS diode.json): resolved
    // with the PEAS resolver (typical first, then the mid-range, then the one printed bound), as the SPICE
    // card models the typical part. The design requirement stays a plain number (SAS designRequirements).
    auto capacitance = [&]() -> std::optional<double> {
        const char* key = "junctionCapacitance";
        if (!block.contains(key)) return std::nullopt;
        const json& v = block.at(key);
        if (vrRequired || !v.is_object()) return number(key);
        try {
            return PEAS::resolve_dimensional_values(v);
        } catch (const std::exception&) {
            throw CiasConversionError(CiasConversionReason::InvalidValue, where + "." + key, "CiasCircuitConverter: diode '" + comp + "' " + where +
                                     "." + key + " has no minimum/nominal/maximum: " + v.dump());
        }
    };
    const auto cj = capacitance();
    const auto vr = number("junctionCapacitanceVr");
    if (!cj) return std::nullopt;
    if (!(*cj > 0.0) || !std::isfinite(*cj))
        throw CiasConversionError(CiasConversionReason::InvalidValue, where + ".junctionCapacitance", "CiasCircuitConverter: diode '" + comp + "' " + where +
                                 ".junctionCapacitance must be > 0 F, got " + num(*cj));
    if (vr && (!(*vr >= 0.0) || !std::isfinite(*vr)))
        throw CiasConversionError(CiasConversionReason::InvalidValue, where + ".junctionCapacitanceVr", "CiasCircuitConverter: diode '" + comp + "' " + where +
                                 ".junctionCapacitanceVr must be >= 0 V, got " + num(*vr));
    if (vrRequired && !vr)
        throw CiasConversionError(CiasConversionReason::MissingField, where + ".junctionCapacitanceVr", "CiasCircuitConverter: diode '" + comp + "' " + where +
                                 ".junctionCapacitance has no junctionCapacitanceVr — the reverse bias "
                                 "it is stated at is required with it");
    return StatedJunctionCapacitance{*cj, vr, where};
}

// The junction-capacitance parameters of a model-less diode card: a selected part's datasheet value
// (electrical.junctionCapacitance) wins; else the design requirement (inputs.designRequirements.
// junctionCapacitance, a design value for a diode that is not selected yet). The value is stated at
// V_R, so CJO = C_j(V_R) * (1 + V_R/VJ)^M, and the card then has exactly C_j at V_R.
// A datasheet C_j with no V_R is emitted as the zero-bias CJO, as it was before V_R was honoured.
// Returns "" when no capacitance is stated.
std::string diode_junction_capacitance_params(const json* elec, const json& doc, const std::string& comp) {
    std::optional<StatedJunctionCapacitance> s;
    if (elec)
        s = read_junction_capacitance(*elec, "manufacturerInfo.datasheetInfo.electrical", comp, false);
    if (!s && doc.contains("inputs") && doc.at("inputs").is_object()
        && doc.at("inputs").contains("designRequirements"))
        s = read_junction_capacitance(doc.at("inputs").at("designRequirements"),
                                      "inputs.designRequirements", comp, true);
    if (!s) return "";
    const double vr = s->vr.value_or(0.0);   // only a datasheet block can lack V_R (see above)
    const double cjo = s->cj * std::pow(1.0 + vr / kDiodeJunctionPotential, kDiodeGradingCoefficient);
    return " CJO=" + num(cjo) + " VJ=" + num(kDiodeJunctionPotential) + " M=" + num(kDiodeGradingCoefficient);
}

// ── Model-less BJT (ABT #2705) ──────────────────────────────────────────────────────────────────
// The ideal junction: the same saturation current as the ideal diode SAS stamps (SAS::IDEAL_DIODE_VF_REF
// = 0.8334 V at SAS::IDEAL_DIODE_I_REF = 1 A, Vt = SAS::IDEAL_DIODE_VT), IS = I_ref*exp(-Vf_ref/Vt)
// = 9.99e-15 A, i.e. MKF's DIDEAL. CIAS does not depend on SAS, so the three reference values are
// restated here; they must stay equal to SasConverter.hpp's.
constexpr double kIdealJunctionVfRef = 0.8334;    // V   (SAS::IDEAL_DIODE_VF_REF)
constexpr double kIdealJunctionIRef  = 1.0;       // A   (SAS::IDEAL_DIODE_I_REF)
constexpr double kIdealJunctionVt    = 0.025852;  // V   (SAS::IDEAL_DIODE_VT, ngspice 27 °C)
double ideal_junction_is() { return kIdealJunctionIRef * std::exp(-kIdealJunctionVfRef / kIdealJunctionVt); }

// .model card of a BJT that carries no spiceModel: a Gummel-Poon card built ONLY from what the document
// states. Polarity and h_FE are required (else throw); RC = Vce(sat)/Ic(sat) only when both are stated;
// TF = 1/(2*pi*fT) only when fT is stated; IS is the ideal junction above. Everything else stays at the
// simulator's Gummel-Poon defaults, which define the ideal transistor.
//   - a bound part: manufacturerInfo.datasheetInfo.part.subType + electrical.dcCurrentGain (resolved);
//   - a seed (no manufacturerInfo): inputs.designRequirements.polarity + minimumDcCurrentGain.
std::string bjt_model_card(const std::string& model, const json& dev, const json& doc, const std::string& comp) {
    const std::string who = "CiasCircuitConverter: bjt '" + comp + "'";
    std::string polarity;
    double bf = 0;
    std::ostringstream extra;
    if (dev.is_object() && dev.contains("manufacturerInfo")) {
        const json& m = dev.at("manufacturerInfo");
        if (!m.contains("datasheetInfo") || !m.at("datasheetInfo").contains("electrical"))
            throw CiasConversionError(CiasConversionReason::MissingField, "manufacturerInfo.datasheetInfo.electrical",
                                      who + " has no manufacturerInfo.datasheetInfo.electrical (a per-die part "
                                      "cannot be one transistor)");
        const json& ds = m.at("datasheetInfo");
        const json& el = ds.at("electrical");
        if (!ds.contains("part") || !ds.at("part").contains("subType"))
            throw CiasConversionError(CiasConversionReason::MissingField, "manufacturerInfo.datasheetInfo.part.subType",
                                      who + " has no part.subType (npn/pnp)");
        polarity = ds.at("part").at("subType").get<std::string>();
        if (!el.contains("dcCurrentGain"))
            throw CiasConversionError(CiasConversionReason::MissingField,
                                      "manufacturerInfo.datasheetInfo.electrical.dcCurrentGain",
                                      who + " has no electrical.dcCurrentGain (h_FE)");
        bf = PEAS::resolve_dimensional_values(el.at("dcCurrentGain"));
        if (el.contains("saturationVoltage") && el.contains("saturationVoltageIc")) {
            const double vce = el.at("saturationVoltage").get<double>();
            const double ic = el.at("saturationVoltageIc").get<double>();
            if (!(vce > 0) || !(ic > 0))
                throw CiasConversionError(CiasConversionReason::InvalidValue,
                                          "manufacturerInfo.datasheetInfo.electrical.saturationVoltage",
                                          who + " has a non-positive saturationVoltage / saturationVoltageIc");
            extra << " RC=" << num(vce / ic);
        }
        if (el.contains("transitionFrequency")) {
            const double ft = el.at("transitionFrequency").get<double>();
            if (!(ft > 0))
                throw CiasConversionError(CiasConversionReason::InvalidValue,
                                          "manufacturerInfo.datasheetInfo.electrical.transitionFrequency",
                                          who + " has a non-positive transitionFrequency");
            extra << " TF=" << num(1.0 / (2.0 * 3.14159265358979323846 * ft));
        }
    } else {
        if (!doc.contains("inputs") || !doc.at("inputs").contains("designRequirements"))
            throw CiasConversionError(CiasConversionReason::MissingField, "inputs.designRequirements",
                                      who + " is a seed without inputs.designRequirements (polarity, "
                                      "minimumDcCurrentGain)");
        const json& dr = doc.at("inputs").at("designRequirements");
        if (!dr.contains("polarity"))
            throw CiasConversionError(CiasConversionReason::MissingField, "inputs.designRequirements.polarity",
                                      who + " seed has no designRequirements.polarity");
        if (!dr.contains("minimumDcCurrentGain"))
            throw CiasConversionError(CiasConversionReason::MissingField, "inputs.designRequirements.minimumDcCurrentGain",
                                      who + " seed has no designRequirements.minimumDcCurrentGain");
        polarity = dr.at("polarity").get<std::string>();
        bf = dr.at("minimumDcCurrentGain").get<double>();
    }
    std::string type;
    if (polarity == "npn") type = "NPN";
    else if (polarity == "pnp") type = "PNP";
    else throw CiasConversionError(CiasConversionReason::InvalidValue, "polarity",
                                   who + " polarity '" + polarity + "' is not npn/pnp");
    if (!(bf > 0))
        throw CiasConversionError(CiasConversionReason::InvalidValue, "dcCurrentGain",
                                  who + " h_FE must be > 0, got " + num(bf));
    return ".model " + model + " " + type + "(IS=" + num(ideal_junction_is()) + " BF=" + num(bf) + extra.str() + ")";
}

// Channel of a model-less MOSFET, which sets the polarity of its gate-to-source switch control.
// No default: a part or seed that does not state its channel is refused.
//   - a bound part: manufacturerInfo.datasheetInfo.part.subType (nChannel / pChannel; a powerBlock or a
//     per-die part without a package subType is not one switch);
//   - a seed (no manufacturerInfo): inputs.designRequirements.channel.
enum class MosfetChannel { N, P };
// Ruling 216 (2026-12-22): a MOSFET whose datasheetInfo.part.gateInterface is 'integratedDriver' has its gate
// driver inside the package and no gate pin. Every MOSFET this emitter writes (the S switch from V_GS(th), or the
// M element of a .model card) is driven from a gate node, so such a record is refused with IntegratedDriverNoGate
// before any gate field is read. A value other than the two SAS defines is InvalidValue; absent = external gate.
void refuse_integrated_driver(const json& dev, const std::string& comp) {
    if (!dev.is_object() || !dev.contains("manufacturerInfo") || !dev.at("manufacturerInfo").is_object()) return;
    const json& mi = dev.at("manufacturerInfo");
    if (!mi.contains("datasheetInfo") || !mi.at("datasheetInfo").is_object()) return;
    const json& ds = mi.at("datasheetInfo");
    if (!ds.contains("part") || !ds.at("part").is_object() || !ds.at("part").contains("gateInterface")) return;
    const std::string f = "manufacturerInfo.datasheetInfo.part.gateInterface";
    const json& gi = ds.at("part").at("gateInterface");
    if (gi == "integratedDriver")
        throw CiasConversionError(CiasConversionReason::IntegratedDriverNoGate, f,
            "CiasCircuitConverter: mosfet '" + comp + "' has an integrated gate driver (part.gateInterface "
            "'integratedDriver'): it has no gate pin, so no gate-driven switch can be emitted for it");
    if (gi != "externalGate")
        throw CiasConversionError(CiasConversionReason::InvalidValue, f,
            "CiasCircuitConverter: mosfet '" + comp + "' part.gateInterface " + gi.dump() +
            " is neither 'externalGate' nor 'integratedDriver'");
}

MosfetChannel mosfet_channel(const json& dev, const json& doc, const std::string& comp) {
    const std::string who = "CiasCircuitConverter: mosfet '" + comp + "'";
    std::string channel, field;
    if (dev.is_object() && dev.contains("manufacturerInfo")) {
        field = "manufacturerInfo.datasheetInfo.part.subType";
        const json& m = dev.at("manufacturerInfo");
        if (!m.is_object() || !m.contains("datasheetInfo") || !m.at("datasheetInfo").is_object()
            || !m.at("datasheetInfo").contains("part") || !m.at("datasheetInfo").at("part").is_object()
            || !m.at("datasheetInfo").at("part").contains("subType"))
            throw CiasConversionError(CiasConversionReason::MissingField, field,
                                      who + " has no part.subType (nChannel/pChannel): its gate control "
                                      "polarity is unknown");
        channel = m.at("datasheetInfo").at("part").at("subType").get<std::string>();
    } else {
        field = "inputs.designRequirements.channel";
        if (!doc.contains("inputs") || !doc.at("inputs").is_object()
            || !doc.at("inputs").contains("designRequirements")
            || !doc.at("inputs").at("designRequirements").is_object()
            || !doc.at("inputs").at("designRequirements").contains("channel"))
            throw CiasConversionError(CiasConversionReason::MissingField, field,
                                      who + " seed has no designRequirements.channel (nChannel/pChannel): its "
                                      "gate control polarity is unknown");
        channel = doc.at("inputs").at("designRequirements").at("channel").get<std::string>();
    }
    if (channel == "nChannel") return MosfetChannel::N;
    if (channel == "pChannel") return MosfetChannel::P;
    throw CiasConversionError(CiasConversionReason::InvalidValue, field,
                              who + " channel '" + channel + "' is not nChannel/pChannel (one switch cannot "
                              "stand for it)");
}

// On-resistance / gate threshold of a model-less MOSFET's switch, read from its
// manufacturerInfo.datasheetInfo.electrical block. No default: a document that does not state the value is
// refused with MissingField (the field path), one whose value does not resolve to a number with InvalidValue.
double mosfet_switch_value(const json* elec, const char* key, const std::string& comp) {
    const std::string field = std::string("manufacturerInfo.datasheetInfo.electrical.") + key;
    const std::string who = "CiasCircuitConverter: mosfet '" + comp + "'";
    if (!elec || !elec->is_object() || !elec->contains(key))
        throw CiasConversionError(CiasConversionReason::MissingField, field,
                                  who + " states no " + key + " (no constant stands in for it)");
    double v;
    try { v = PEAS::resolve_dimensional_values(elec->at(key)); }
    catch (const std::exception&) {
        throw CiasConversionError(CiasConversionReason::InvalidValue, field,
                                  who + " " + key + " has no numeric value (nominal/minimum/maximum)");
    }
    if (!std::isfinite(v))
        throw CiasConversionError(CiasConversionReason::InvalidValue, field, who + " " + key + " is not finite");
    return v;
}

// The same value for a bare model-less MOSFET (a seed, no part bound, no manufacturerInfo): the design value its
// inputs.designRequirements states (SAS onResistance / gateThresholdVoltage, Alf 2026-12-03). Absent ->
// MissingField with that field path; not a number -> InvalidValue. There is no default.
double mosfet_design_value(const json& doc, const char* key, const std::string& comp) {
    const std::string field = std::string("inputs.designRequirements.") + key;
    const std::string who = "CiasCircuitConverter: mosfet '" + comp + "'";
    if (!doc.contains("inputs") || !doc.at("inputs").is_object() || !doc.at("inputs").contains("designRequirements")
        || !doc.at("inputs").at("designRequirements").is_object()
        || !doc.at("inputs").at("designRequirements").contains(key))
        throw CiasConversionError(CiasConversionReason::MissingField, field,
                                  who + " is bare (no part bound) and its design requirements state no " + key +
                                  " (no constant stands in for it)");
    const json& v = doc.at("inputs").at("designRequirements").at(key);
    if (!v.is_number() || !std::isfinite(v.get<double>()))
        throw CiasConversionError(CiasConversionReason::InvalidValue, field, who + " " + key + " is not a finite number");
    return v.get<double>();
}

// Net node name for a connection: a net exposed at a brick port takes the port name, else the
// connection's own (brick-local) name. A net exposed at TWO ports is an error: one net can carry
// only one node name, and silently picking one leaves the other .subckt header port dangling.
std::string net_node_name(const Connection& conn) {
    std::string portName;
    for (const auto& ep : conn.endpoints) {
        if (ep.isPortEndpoint()) {
            if (!portName.empty())
                throw CiasConversionError(CiasConversionReason::NetAtTwoPorts, "connections." + conn.name,
                    "CiasCircuitConverter: net '" + conn.name + "' is exposed at two ports ('" +
                    portName + "' and '" + ep.port + "') — tie two brick ports together with an "
                    "explicit 0 V source component instead");
            portName = ep.port;
        }
    }
    return portName.empty() ? conn.name : portName;
}

// Traverse data[keys...] and resolve a dimensionWithTolerance (or bare number) to a scalar
// with the canonical PEAS semantics (nominal -> mean(min,max) -> max -> min; throws when empty).
double resolved_at(const json& data, std::initializer_list<const char*> keys, const std::string& what) {
    const json* cur = &data;
    for (const char* k : keys) {
        if (!cur->is_object() || !cur->contains(k))
            throw CiasConversionError(CiasConversionReason::MissingField, std::string(k), "CiasCircuitConverter: missing '" + std::string(k) + "' for " + what);
        cur = &cur->at(k);
    }
    try {
        return PEAS::resolve_dimensional_values(*cur);
    } catch (const std::exception&) {
        throw CiasConversionError(CiasConversionReason::MissingField, what, "CiasCircuitConverter: no numeric value (nominal/minimum/maximum) for " + what);
    }
}

// ---- a magnetic part's own datasheet block ---------------------------------
// MAS keeps a magnetic's measured electrical data in an ARRAY, one entry per
// winding-ish subtype ({subtype:"inductor", inductance, dcResistance,
// selfResonantFrequency, inductancePoints, ...}). These read the first entry,
// which is the two-terminal inductor case and the only one this tier claims.
const json* ds_electrical(const json& mag) {
    if (!mag.is_object() || !mag.contains("manufacturerInfo")) return nullptr;
    const json& mi = mag.at("manufacturerInfo");
    if (!mi.is_object() || !mi.contains("datasheetInfo")) return nullptr;
    const json& di = mi.at("datasheetInfo");
    if (!di.is_object() || !di.contains("electrical")) return nullptr;
    const json& el = di.at("electrical");
    if (el.is_array()) return el.empty() ? nullptr : &el.at(0);
    return el.is_object() ? &el : nullptr;
}

std::optional<double> ds_num(const json* obj, const char* key) {
    if (!obj || !obj->is_object() || !obj->contains(key)) return std::nullopt;
    try {
        double v = PEAS::resolve_dimensional_values(obj->at(key));
        if (std::isfinite(v) && v > 0) return v;
    } catch (const std::exception&) {}
    return std::nullopt;
}

std::optional<double> ds_inductance(const json& mag) {
    return ds_num(ds_electrical(mag), "inductance");
}

// Psi(i) from the part's measured L(I) curve, by trapezoidal integration, and
// mirrored odd about the origin. An EVEN flux would make the inductor generate
// energy on the negative half-cycle.
//
// Returns empty when the record states fewer than two usable points — the
// caller then emits the plain linear inductor, which is what "no curve" means.
std::vector<std::pair<double, double>> flux_table(const json* el, double L) {
    std::vector<std::pair<double, double>> out;
    if (!el || !el->is_object() || !el->contains("inductancePoints")) return out;
    const json& pts = el->at("inductancePoints");
    if (!pts.is_array()) return out;
    std::vector<std::pair<double, double>> li;   // (current, inductance)
    for (const auto& p : pts) {
        if (!p.is_object() || !p.contains("current") || !p.contains("inductance")) continue;
        try {
            const double i = PEAS::resolve_dimensional_values(p.at("current"));
            const double l = PEAS::resolve_dimensional_values(p.at("inductance"));
            if (std::isfinite(i) && std::isfinite(l) && i >= 0 && l > 0) li.emplace_back(i, l);
        } catch (const std::exception&) {}
    }
    if (li.size() < 2) return out;
    std::sort(li.begin(), li.end());
    if (li.front().first != 0.0) li.insert(li.begin(), {0.0, L});
    std::vector<std::pair<double, double>> pos{{0.0, 0.0}};
    for (size_t k = 1; k < li.size(); ++k) {
        const double di = li[k].first - li[k - 1].first;
        const double psi = pos.back().second + 0.5 * (li[k].second + li[k - 1].second) * di;
        pos.emplace_back(li[k].first, psi);
    }
    for (auto it = pos.rbegin(); it != pos.rend(); ++it)
        if (it->first > 0.0) out.emplace_back(-it->first, -it->second);
    out.insert(out.end(), pos.begin(), pos.end());
    return out;
}

// Resolve a leaf json value that may be a bare number or a dimensionWithTolerance.
double resolved_leaf(const json& v, const std::string& what) {
    try {
        return PEAS::resolve_dimensional_values(v);
    } catch (const std::exception&) {
        throw CiasConversionError(CiasConversionReason::MissingField, what, "CiasCircuitConverter: no numeric value for " + what);
    }
}

std::string simulator_name(CircuitSimulator t) {
    switch (t) {
        case CircuitSimulator::Ngspice: return "Ngspice";
        case CircuitSimulator::Ltspice: return "Ltspice";
        case CircuitSimulator::NL5:     return "NL5";
        case CircuitSimulator::Simba:   return "Simba";
        case CircuitSimulator::Plecs:   return "Plecs";
    }
    return "unknown";
}

// Sibling current reference: i(<designator>) -> I(V<designator>). Source-nature components are
// emitted as V<name>/I<name> elements; a 0 V source is an ideal ammeter whose branch current a
// sibling behavioral expression references as i(<designator>) (see the PEAS `source` nature).
std::string subst_sibling_currents(const std::string& expr) {
    static const std::regex re(R"(\bi\s*\(\s*([A-Za-z_]\w*)\s*\))");
    return std::regex_replace(expr, re, "I(V$1)");
}

// A number at full double precision: the shortest decimal that reads back as the same double (at most 17
// significant digits, std::to_chars), for coefficients whose expression cancels: the piecewiseLinearCapacitance
// sum (below) adds terms up to ~1e5 times the capacitance they leave.
std::string num17(double v) {
    std::array<char, 64> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), v);
    if (res.ec != std::errc())
        throw std::logic_error("CiasCircuitConverter: std::to_chars failed on a finite double");
    return std::string(buf.data(), res.ptr);
}

// The ngspice Norton realisation of a two-terminal charge element whose charge is Q(v), v = V(n1,n2), given by
// the ngspice expression `charge` (piecewiseLinearCharge and piecewiseLinearCapacitance; the reasoning for every
// card is in the piecewiseLinearCharge branch of emit_peas_cards):
//   B<name>   0 q__<name> I=(S/R0)*(charge-q0)   Norton source; Rb_<name> q__<name> 0 R0: V(q__) = S*(Q(v)-q0)
//   Cq_<name> q__<name> qc__<name> 1/S           the charge on a real capacitor: its current is dQ/dt
//   Rqs_<name> qc__<name> 0 R0                   V(qc__)/R0 = that current, through a kPwlChargeTau lag
//   G<name>   n1 n2 qc__<name> 0 1/R0            drives it n1 -> n2
// S = 1/cMax (cMax = the element's largest capacitance, > 0), R0 = tau*S/2, so (Rb + Rqs)*Cq = tau.
void emit_norton_charge(std::ostream& body, const std::string& name, const std::string& n1, const std::string& n2,
                        const std::string& charge, double cMax, double q0) {
    const double scale = 1.0 / cMax;   // V per C
    const double r0 = kPwlChargeTau * scale / 2.0;   // Rb = Rs = r0, so (Rb + Rs) * Cq = tau
    const std::string n_q = "q__" + name;
    const std::string n_qc = "qc__" + name;
    body << "* " << name << ": charge held by Cq_" << name << " = 1/S, S = " << num(scale)
         << " V/C (1/the largest C), q0 = " << num(q0) << " C; B" << name << " and Rb_"
         << name << " (Norton) drive V(" << n_q << ") = S*(Q(v)-q0); the terminal current is V("
         << n_qc << ")/Rqs_" << name << " = dQ/dt through a " << num(kPwlChargeTau)
         << " s lag; G" << name << " carries it\n";
    body << "B" << name << " 0 " << n_q << " I=" << num(scale / r0) << "*(" << charge << "-(" << num(q0) << "))\n";
    body << "Rb_" << name << " " << n_q << " 0 " << num(r0) << "\n";
    body << "Cq_" << name << " " << n_q << " " << n_qc << " " << num(1.0 / scale) << "\n";
    body << "Rqs_" << name << " " << n_qc << " 0 " << num(r0) << "\n";
    body << "G" << name << " " << n1 << " " << n2 << " " << n_qc << " 0 " << num(1.0 / r0) << "\n";
}

// Numeric evaluation of a PEAS flux/charge expression (the form the atom states: own 'i', own 'v',
// sibling 'i(<designator>)', numbers with SPICE scale suffixes, the ngspice B-source operators and
// functions). It is used ONLY to size the scaled auxiliary node of the implicit realization (S and the
// reference value at the origin, see the flux/charge branch); the deck carries the expression itself,
// so a function this evaluator lacks is a typed refusal, never a guessed value.
//
// Every variable (own i, own v and every sibling current) is set to the same probe value `x`.
class NatureExpression {
public:
    NatureExpression(std::string expr, std::string component)
        : s_(std::move(expr)), component_(std::move(component)) {}

    double at(double x) {
        x_ = x;
        p_ = 0;
        const double r = ternary();
        skip();
        if (p_ != s_.size())
            fail("unexpected '" + s_.substr(p_, 1) + "' at offset " + std::to_string(p_));
        return r;
    }

private:
    std::string s_, component_;
    size_t p_ = 0;
    double x_ = 0.0;

    [[noreturn]] void fail(const std::string& why) const {
        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.expression",
            "CiasCircuitConverter: behavioral '" + component_ + "' expression '" + s_ +
            "' cannot be evaluated to size its implicit realization: " + why);
    }
    void skip() { while (p_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[p_]))) ++p_; }
    bool eat(const char* tok) {
        skip();
        const size_t n = std::char_traits<char>::length(tok);
        if (s_.compare(p_, n, tok) == 0) { p_ += n; return true; }
        return false;
    }
    void expect(const char* tok) { if (!eat(tok)) fail(std::string("expected '") + tok + "'"); }

    double ternary() {
        const double c = lor();
        if (eat("?")) {
            const double a = ternary();
            expect(":");
            const double b = ternary();
            return c != 0.0 ? a : b;
        }
        return c;
    }
    double lor() { double a = land(); while (eat("||")) { const double b = land(); a = (a != 0.0 || b != 0.0); } return a; }
    double land() { double a = cmp(); while (eat("&&")) { const double b = cmp(); a = (a != 0.0 && b != 0.0); } return a; }
    double cmp() {
        const double a = add();
        if (eat("<=")) return a <= add();
        if (eat(">=")) return a >= add();
        if (eat("==")) return a == add();
        if (eat("!=")) return a != add();
        if (eat("<")) return a < add();
        if (eat(">")) return a > add();
        return a;
    }
    double add() {
        double a = mul();
        for (;;) {
            if (eat("+")) a += mul();
            else if (eat("-")) a -= mul();
            else return a;
        }
    }
    double mul() {
        double a = unary();
        for (;;) {
            skip();
            if (s_.compare(p_, 2, "**") == 0) return a;   // power binds tighter: handled in power()
            if (eat("*")) a *= unary();
            else if (eat("/")) a /= unary();
            else return a;
        }
    }
    double unary() {
        if (eat("-")) return -unary();
        if (eat("+")) return unary();
        if (eat("!")) return unary() == 0.0 ? 1.0 : 0.0;
        return power();
    }
    double power() {
        const double b = primary();
        if (eat("**") || eat("^")) return std::pow(b, unary());   // right-associative
        return b;
    }
    double number() {
        const size_t start = p_;
        while (p_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[p_])) || s_[p_] == '.')) ++p_;
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            size_t q = p_ + 1;
            if (q < s_.size() && (s_[q] == '+' || s_[q] == '-')) ++q;
            if (q < s_.size() && std::isdigit(static_cast<unsigned char>(s_[q]))) {
                p_ = q;
                while (p_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[p_]))) ++p_;
            }
        }
        double v = 0.0;
        try { v = std::stod(s_.substr(start, p_ - start)); }
        catch (const std::exception&) { fail("malformed number at offset " + std::to_string(start)); }
        // SPICE scale suffix (case-insensitive), then any unit letters, which SPICE ignores.
        size_t q = p_;
        while (q < s_.size() && std::isalpha(static_cast<unsigned char>(s_[q]))) ++q;
        std::string suf = s_.substr(p_, q - p_);
        for (auto& ch : suf) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        p_ = q;
        if (suf.empty()) return v;
        if (suf.rfind("meg", 0) == 0) return v * 1e6;
        if (suf.rfind("mil", 0) == 0) return v * 25.4e-6;
        switch (suf[0]) {
            case 't': return v * 1e12;
            case 'g': return v * 1e9;
            case 'k': return v * 1e3;
            case 'm': return v * 1e-3;
            case 'u': return v * 1e-6;
            case 'n': return v * 1e-9;
            case 'p': return v * 1e-12;
            case 'f': return v * 1e-15;
            default: fail("unknown scale suffix '" + suf + "'");
        }
    }
    std::vector<double> args() {
        std::vector<double> a;
        if (eat(")")) return a;
        a.push_back(ternary());
        while (eat(",")) a.push_back(ternary());
        expect(")");
        return a;
    }
    double primary() {
        skip();
        if (p_ >= s_.size()) fail("unexpected end");
        const char ch = s_[p_];
        if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '.') return number();
        if (eat("(")) { const double v = ternary(); expect(")"); return v; }
        if (!(std::isalpha(static_cast<unsigned char>(ch)) || ch == '_'))
            fail("unexpected '" + std::string(1, ch) + "' at offset " + std::to_string(p_));
        const size_t start = p_;
        while (p_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[p_])) || s_[p_] == '_')) ++p_;
        std::string id = s_.substr(start, p_ - start);
        for (auto& c2 : id) c2 = static_cast<char>(std::tolower(static_cast<unsigned char>(c2)));
        skip();
        const bool call = p_ < s_.size() && s_[p_] == '(';
        if (!call) {
            if (id == "i" || id == "v") return x_;   // own port current / own branch voltage
            fail("unknown identifier '" + id + "'");
        }
        if (id == "i") {   // sibling current i(<designator>)
            ++p_;
            skip();
            while (p_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[p_])) || s_[p_] == '_')) ++p_;
            expect(")");
            return x_;
        }
        ++p_;
        const std::vector<double> a = args();
        auto need = [&](size_t n) {
            if (a.size() != n)
                fail("function '" + id + "' takes " + std::to_string(n) + " argument(s), got " + std::to_string(a.size()));
        };
        static const std::map<std::string, double (*)(double)> unary_fns = {
            {"abs", [](double t) { return std::fabs(t); }},  {"sqrt", [](double t) { return std::sqrt(t); }},
            {"exp", [](double t) { return std::exp(t); }},   {"ln", [](double t) { return std::log(t); }},
            {"log", [](double t) { return std::log(t); }},   {"log10", [](double t) { return std::log10(t); }},
            {"sin", [](double t) { return std::sin(t); }},   {"cos", [](double t) { return std::cos(t); }},
            {"tan", [](double t) { return std::tan(t); }},   {"asin", [](double t) { return std::asin(t); }},
            {"acos", [](double t) { return std::acos(t); }}, {"atan", [](double t) { return std::atan(t); }},
            {"sinh", [](double t) { return std::sinh(t); }}, {"cosh", [](double t) { return std::cosh(t); }},
            {"tanh", [](double t) { return std::tanh(t); }}, {"asinh", [](double t) { return std::asinh(t); }},
            {"acosh", [](double t) { return std::acosh(t); }}, {"atanh", [](double t) { return std::atanh(t); }},
            {"floor", [](double t) { return std::floor(t); }}, {"ceil", [](double t) { return std::ceil(t); }},
            {"sgn", [](double t) { return t > 0.0 ? 1.0 : (t < 0.0 ? -1.0 : 0.0); }},
            {"u", [](double t) { return t > 0.0 ? 1.0 : 0.0; }},
            {"uramp", [](double t) { return t > 0.0 ? t : 0.0; }},
        };
        if (auto it = unary_fns.find(id); it != unary_fns.end()) { need(1); return it->second(a[0]); }
        if (id == "pow") { need(2); return std::pow(a[0], a[1]); }
        if (id == "pwr") { need(2); return (a[0] < 0.0 ? -1.0 : 1.0) * std::pow(std::fabs(a[0]), a[1]); }
        if (id == "min") { need(2); return std::min(a[0], a[1]); }
        if (id == "max") { need(2); return std::max(a[0], a[1]); }
        fail("function '" + id + "' is not supported");
    }
};

// Largest |slope| of a sampled function on [lo, hi]: the largest chord slope over kSlopeSegments equal
// segments, then the steepest segment (with its two neighbours) re-sampled kSlopeRefine times, each pass
// 16 sub-segments over the current window, so a narrow peak of the derivative is resolved to a window of
// (hi - lo) / kSlopeSegments * (3/16)^kSlopeRefine = 2.3e-7 of the range. No finer: a chord over a window
// w carries a rounding error of about eps*|f|/(w*slope), which at 2.3e-7 of the range stays near 1e-9
// relative (8 passes, 6.5e-10 of the range, put 4e-8 on a linear 1 nF). `f` must be finite at every
// sample; the caller checks that through `onNonFinite`.
constexpr int kSlopeSegments = 1024;
constexpr int kSlopeRefine = 5;

template <class F, class Bad>
double max_abs_slope(F&& f, double lo, double hi, Bad&& onNonFinite) {
    auto sample = [&](double x) {
        const double y = f(x);
        if (!std::isfinite(y)) onNonFinite(x, y);
        return y;
    };
    double best = 0.0, bestA = lo, bestB = hi;
    double xa = lo, ya = sample(lo);
    for (int k = 1; k <= kSlopeSegments; ++k) {
        const double xb = lo + (hi - lo) * static_cast<double>(k) / kSlopeSegments;
        const double yb = sample(xb);
        const double s = std::fabs(yb - ya) / (xb - xa);
        if (s > best) { best = s; bestA = xa; bestB = xb; }
        xa = xb; ya = yb;
    }
    for (int pass = 0; pass < kSlopeRefine; ++pass) {
        const double w = bestB - bestA;
        const double a = std::max(lo, bestA - w), b = std::min(hi, bestB + w);
        double pa = a, qa = sample(a);
        for (int k = 1; k <= 16; ++k) {
            const double pb = a + (b - a) * static_cast<double>(k) / 16.0;
            const double qb = sample(pb);
            const double s = std::fabs(qb - qa) / (pb - pa);
            if (s > best) { best = s; bestA = pa; bestB = pb; }
            pa = pb; qa = qb;
        }
    }
    return best;
}

// Scale and origin value of the implicit realization of a flux/charge expression f over the caller-stated
// range [lo, hi] of its own variable. The aux node carries S*(f - f(0)) with S = 1/max|df/dx| on the range
// (max_abs_slope; every variable of the expression, own i, own v and sibling currents, takes the same probe
// value x), so the aux voltage moves no faster than the element's own variable (a linear element of value K
// gets S = 1/K and the aux node carries its own voltage/current exactly). S only conditions the matrix and
// sets the Norton resistances; the solution does not depend on it beyond the stated lag. A non-finite value
// on the range, at 0, or a slope that is zero on the whole range is refused (InvalidValue).
std::pair<double, double> nature_scale(const std::string& expr, const std::string& component,
                                       const std::string& nature, double lo, double hi) {
    NatureExpression f(expr, component);
    auto refuse = [&](const std::string& why) {
        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.expression",
            "CiasCircuitConverter: behavioral " + nature + " '" + component + "' expression '" + expr + "' " + why);
    };
    const double f0 = f.at(0.0);
    if (!std::isfinite(f0)) refuse("is not finite at 0 (" + num(f0) + "): no reference for its implicit realization");
    const double slope = max_abs_slope([&](double x) { return f.at(x); }, lo, hi, [&](double x, double y) {
        refuse("is not finite at " + num(x) + " (" + num(y) + ") inside its stated range [" + num(lo) + ", " +
               num(hi) + "]");
    });
    if (!(slope > 0.0) || !std::isfinite(slope))
        refuse("has slope " + num(slope) + " on its stated range [" + num(lo) + ", " + num(hi) +
               "]: no scale for its implicit realization");
    return {1.0 / slope, f0};
}

// The ngspice realization of a state element (charge Q or flux linkage Psi) whose value is `state`, an
// ngspice expression, between terminals n1 and n2. The state is held on a REAL capacitor, so the
// transient method integrates it implicitly and the Jacobian carries its derivative (ngspice's ddt()
// would be an explicit finite difference over previous accepted points with a zero parse-tree
// derivative: ptfuncs.c PTddt, inpptree.c PTF_DDT). Norton form, the piecewiseLinearCharge realization
// (see the long note there for why no voltage-source branch may carry the capacitor's current):
//   B<name>        0 <aux> I=(S/R0)*((state)-(ref))   Norton source
//   Rb_<name>      <aux> 0 R0                          open-circuit V(aux) = S*(state - ref)
//   C<tag>_<name>  <aux> <auxc> 1/S                    its current is d(state)/dt (through the lag)
//   R<tag>s_<name> <auxc> 0 R0                         V(auxc)/R0 = that current
//   charge: G<name> n1 n2 <auxc> 0 1/R0                drives dQ/dt from n1 to n2 (a current)
//   flux:   E<name> n1 n2 <auxc> 0 1/R0                puts dPsi/dt across n1..n2 (a voltage)
// R0 = kPwlChargeTau*S/2, so (Rb + R<tag>s)*C<tag> = tau: the realized derivative is d(state)/dt
// through a first-order lag tau, |error| <= tau*max|d2(state)/dt2|. Every unknown of the realization is a
// node voltage except the flux E branch, whose current is the inductor current itself (a state, not a
// C*dv/h current), so no Newton-checked branch current carries C/h. A shunt (.options cshunt / rshunt) on
// <aux> is fed by the Norton source (error i_shunt*R0) and one on <auxc> sits in parallel with R0 (pole far
// above the lag corner). The caller chooses S <= 1/max slope (C_max, L_max): then V(aux) never outruns the
// element's own variable, which the Newton voltage tolerances then weigh like a node voltage.
// A charge is emitted by emit_norton_charge (the piecewiseLinearCharge cards with Q = the state expression,
// cMax = 1/S); a flux by the same cards with E in place of G.
// R0 of the Norton realization for a scale S: (Rb + Rs)*Cq = 2*R0/S = kPwlChargeTau.
double implicit_state_r0(double scale) { return kPwlChargeTau * scale / 2.0; }

void emit_implicit_state(std::ostream& body, const std::string& name, const std::string& n1,
                         const std::string& n2, const std::string& state, double scale, double ref, bool flux) {
    if (!flux) {
        // A charge is the piecewiseLinearCharge realization with Q(v) = the expression: one emitter for both.
        emit_norton_charge(body, name, n1, n2, "(" + state + ")", 1.0 / scale, ref);
        return;
    }
    const std::string aux = "psi__" + name;
    const std::string auxc = "psic__" + name;
    const double r0 = implicit_state_r0(scale);
    body << "* " << name << ": flux linkage held by Cpsi_" << name << " = 1/S, S = " << num(scale)
         << " A/Wb, psi0 = " << num(ref) << " Wb; B" << name << " and Rb_" << name << " (Norton) drive V("
         << aux << ") = S*(Psi-psi0); V(" << auxc << ")/Rpsis_" << name << " = dPsi/dt through a "
         << num(kPwlChargeTau) << " s lag; E" << name << " carries it\n";
    body << "B" << name << " 0 " << aux << " I=" << num(scale / r0) << "*((" << state << ")-(" << num(ref) << "))\n";
    body << "Rb_" << name << " " << aux << " 0 " << num(r0) << "\n";
    body << "Cpsi_" << name << " " << aux << " " << auxc << " " << num(1.0 / scale) << "\n";
    body << "Rpsis_" << name << " " << auxc << " 0 " << num(r0) << "\n";
    body << "E" << name << " " << n1 << " " << n2 << " " << auxc << " 0 " << num(1.0 / r0) << "\n";
}

// The element's own terminal current (entering terminal 1) as an ngspice expression. Flux: E is a voltage
// branch in the terminal path, so it is I(E<name>) (positive from n1 through E to n2). Charge: G drives
// V(qc__<name>)/R0 = dQ/dt from n1 to n2, so it is that expression.
std::string state_own_current(const std::string& name, bool flux, double scale) {
    if (flux) return "I(E" + name + ")";
    return "(" + num(1.0 / implicit_state_r0(scale)) + "*V(qc__" + name + "))";
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Constructor / factory
// ─────────────────────────────────────────────────────────────────────────────

CiasCircuitConverter::CiasCircuitConverter(CircuitSimulator target) : target_(target) {}

std::shared_ptr<CiasCircuitConverter> CiasCircuitConverter::create(CircuitSimulator target) {
    return std::make_shared<CiasCircuitConverter>(target);
}

SpiceDialect CiasCircuitConverter::spice_dialect() const {
    return target_ == CircuitSimulator::Ltspice ? SpiceDialect::Ltspice : SpiceDialect::Ngspice;
}

// ─────────────────────────────────────────────────────────────────────────────
// PEAS-atom SPICE card generation — renders R/C/L/D/Q/M/S/K/B/V/I cards from PEAS data.
// ─────────────────────────────────────────────────────────────────────────────

std::string CiasCircuitConverter::emit_peas_cards(const CiasCircuit& circuit, SpiceDialect dialect) const {
    // Behavioural ternary per dialect: ngspice (c)?(a):(b), LTspice if(c,a,b).
    auto tern = [dialect](const std::string& cond, const std::string& a, const std::string& b) {
        return dialect == SpiceDialect::Ltspice ? ("if(" + cond + "," + a + "," + b + ")")
                                                : ("(" + cond + ")?(" + a + "):(" + b + ")");
    };

    // Build (component, pin) -> node map and component -> used-pin set from the connections.
    std::map<std::pair<std::string, std::string>, std::string> pinNode;
    std::map<std::string, std::set<std::string>> usedPins;
    for (const auto& conn : circuit.connections) {
        const std::string node = net_node_name(conn);
        for (const auto& ep : conn.endpoints)
            if (ep.isPinEndpoint()) {
                pinNode[{ep.component, ep.pin}] = node;
                usedPins[ep.component].insert(ep.pin);
            }
    }
    auto node_of = [&](const std::string& comp, const std::string& pin) -> std::string {
        auto it = pinNode.find({comp, pin});
        if (it == pinNode.end())
            // A genuinely-floating pin: its net is touched by a single endpoint in the
            // source, so it is absent from the connection graph (which needs >=2). Emit a
            // unique node name so the pin stays floating — faithful, not an error.
            return "nfloat_" + comp + "_" + pin;
        return it->second;
    };
    // Guard against typo'd pin names in connections: a connection referencing pin "gat" of a
    // MOSFET would otherwise silently leave the real "gate" floating.
    auto check_pins = [&](const std::string& comp, const std::string& kind,
                          const std::set<std::string>& allowed) {
        auto it = usedPins.find(comp);
        if (it == usedPins.end()) return;
        for (const auto& p : it->second)
            if (!allowed.count(p)) {
                std::string exp;
                for (const auto& a : allowed) exp += (exp.empty() ? "" : "/") + a;
                throw CiasConversionError(CiasConversionReason::UnknownPin, p,
                    "CiasCircuitConverter: connection references unknown pin '" + p + "' of " +
                    kind + " '" + comp + "' (expected: " + exp + ")");
            }
    };

    // Does this circuit contain any K-coupled (multi-winding) magnetic? Only then does a
    // mutual-inductance matrix exist to be ill-conditioned, so only then do inductors get
    // the tiny native Rser regularizer. An ISOLATED ideal inductor must stay ideal: adding
    // even 1e-9 Ω shifts LTspice's low-frequency |Z| (a sub-milliohm ideal-inductor quirk),
    // which would make single-inductor parts diverge from the vendor model.
    bool circuitHasCoupling = false;
    for (const auto& c : circuit.components) {
        const json& d = c.data;
        if (d.is_object() && d.contains("magnetic")
            && d.contains("inputs") && d.at("inputs").is_object()
            && d.at("inputs").contains("designRequirements")
            && d.at("inputs").at("designRequirements").contains("turnsRatios")
            && d.at("inputs").at("designRequirements").at("turnsRatios").is_array()
            && !d.at("inputs").at("designRequirements").at("turnsRatios").empty()) {
            circuitHasCoupling = true;
            break;
        }
    }

    std::ostringstream body;
    for (const auto& c : circuit.components) {
        const json& d = c.data;
        if (!d.is_object()) {
            // A URI-form `data` is legal CIAS, not corruption — it just has to be
            // RESOLVED before a netlist can be emitted. Say that, instead of the old
            // "has no PEAS data object", which reads like the brick is broken and sent
            // more than one reader looking for a defect that was not there (ABT #540).
            if (d.is_string())
                throw CiasConversionError(CiasConversionReason::UnresolvedReference, "data",
                    "CiasCircuitConverter: component '" + c.name + "' is an unresolved "
                    "catalogue reference (" + d.get<std::string>() + "). Resolve it to an "
                    "inline PEAS document before emitting — this converter does not read "
                    "part-data files.");
            throw CiasConversionError(CiasConversionReason::InvalidValue, "data",
                "CiasCircuitConverter: component '" + c.name + "' has no PEAS data object");
        }

        if (d.contains("resistor")) {
            check_pins(c.name, "resistor", {"1", "2"});
            // THE PART FIRST, the requirement last — the same order as the capacitor
            // below, and for the same reason: a catalogue resistor is the thing being
            // simulated and has no `inputs` at all (ABT #1136).
            //   1. modelParams   r, plus tcr1/tcr2 if the record states them
            //   2. datasheetInfo electrical.resistance
            //   3. inputs        the requirement
            //   4. neither       throw
            const json& resd = d.at("resistor");
            const json* rdi = nullptr;
            if (resd.contains("manufacturerInfo") && resd.at("manufacturerInfo").is_object() &&
                resd.at("manufacturerInfo").contains("datasheetInfo") &&
                resd.at("manufacturerInfo").at("datasheetInfo").is_object())
                rdi = &resd.at("manufacturerInfo").at("datasheetInfo");
            auto ropt = [&](const json* obj, const char* key) -> std::optional<double> {
                if (!obj || !obj->is_object() || !obj->contains(key)) return std::nullopt;
                try {
                    double v = PEAS::resolve_dimensional_values(obj->at(key));
                    if (std::isfinite(v)) return v;
                } catch (const std::exception&) {}
                return std::nullopt;
            };
            const json* rmp = (rdi && rdi->contains("modelParams") &&
                               rdi->at("modelParams").is_object())
                                  ? &rdi->at("modelParams") : nullptr;
            const json* rel = (rdi && rdi->contains("electrical") &&
                               rdi->at("electrical").is_object())
                                  ? &rdi->at("electrical") : nullptr;
            std::optional<double> rv = ropt(rmp, "r"), tc1, tc2;
            if (rv) { tc1 = ropt(rmp, "tcr1"); tc2 = ropt(rmp, "tcr2"); }
            if (!rv) rv = ropt(rel, "resistance");
            if (!rv && d.contains("inputs"))
                rv = resolved_at(d, {"inputs", "designRequirements", "resistance"},
                                 "resistor " + c.name);
            if (!rv)
                throw CiasConversionError(CiasConversionReason::MissingField, "resistance",
                    "CiasCircuitConverter: resistor '" + c.name + "' states no resistance — "
                    "it has neither a manufacturerInfo.datasheetInfo (modelParams.r or "
                    "electrical.resistance) nor inputs.designRequirements.resistance. "
                    "There is nothing here to simulate.");
            double r = *rv;
            // A 0 Ohm resistor is a short (e.g. a dc-0 ammeter source we mapped to R).
            // LTspice rejects R=0 ("Resistance must not be zero") and ngspice's handling is
            // version-dependent; emit a negligible value instead (kZeroOhmRealization,
            // electrically a short). Realization workaround, not a data default.
            if (r == 0.0) r = kZeroOhmRealization;
            body << "R" << c.name << " " << node_of(c.name, "1") << " " << node_of(c.name, "2")
                 << " " << num(r);
            // Temperature coefficients ride the card when the part states them, and are
            // simply absent when it does not — never defaulted to zero, which would assert
            // a flat resistor rather than an unmeasured one.
            if (tc1) body << " TC1=" << num(*tc1);
            if (tc2) body << " TC2=" << num(*tc2);
            body << "\n";
        }
        else if (d.contains("capacitor")) {
            check_pins(c.name, "capacitor", {"1", "2"});
            const json& capd = d.at("capacitor");
            const std::string n1 = node_of(c.name, "1"), n2 = node_of(c.name, "2");

            // THE PART FIRST, the requirement only as the last resort. A catalogue
            // capacitor is the thing being simulated; a designRequirements capacitance is
            // what somebody asked for before there was a part. Preferring the requirement
            // threw away everything the part knows, and reading ONLY the requirement made a
            // real part unlowerable — a TAS capacitor has no `inputs` at all (ABT #1136).
            //
            // Order, in decreasing fidelity:
            //   1. modelParams        the vendor's own equivalent circuit: Rs + Ls + Cs,
            //                         with Riso shunting the capacitor element.
            //   2. datasheetInfo      the rated capacitance, plus the ESR if the record
            //                         states one. What is absent is simply not emitted —
            //                         never defaulted, so an unstated ESR is a missing
            //                         resistor and not a guessed one.
            //   3. inputs             no part data at all: an ideal C from the requirement.
            //   4. neither            throw. There is nothing here to simulate.
            const json* di = nullptr;
            if (capd.contains("manufacturerInfo") && capd.at("manufacturerInfo").is_object() &&
                capd.at("manufacturerInfo").contains("datasheetInfo") &&
                capd.at("manufacturerInfo").at("datasheetInfo").is_object())
                di = &capd.at("manufacturerInfo").at("datasheetInfo");

            auto opt_num = [&](const json* obj, const char* key) -> std::optional<double> {
                if (!obj || !obj->is_object() || !obj->contains(key)) return std::nullopt;
                try {
                    double v = PEAS::resolve_dimensional_values(obj->at(key));
                    if (std::isfinite(v) && v > 0) return v;
                } catch (const std::exception&) {}
                return std::nullopt;
            };

            const json* mp = (di && di->contains("modelParams") &&
                              di->at("modelParams").is_object())
                                 ? &di->at("modelParams") : nullptr;
            const json* el = (di && di->contains("electrical") &&
                              di->at("electrical").is_object())
                                 ? &di->at("electrical") : nullptr;

            std::optional<double> cs, rs, ls, riso;
            if (mp) {
                cs = opt_num(mp, "cs");
                rs = opt_num(mp, "rs");
                ls = opt_num(mp, "ls");
                riso = opt_num(mp, "riso");
            }
            // modelParams without a capacitance is not an equivalent circuit; fall through
            // to the rated value rather than emitting parasitics around nothing.
            if (!cs) {
                cs = opt_num(el, "capacitance");
                if (cs && !rs) rs = opt_num(el, "esr");
            }
            // `inputs` is a SIBLING of the discriminator key in a PEAS document
            // ({capacitor:{…}, inputs:{…}}), not a member of the capacitor.
            if (!cs && d.contains("inputs"))
                cs = resolved_at(d, {"inputs", "designRequirements", "capacitance"},
                                 "capacitor " + c.name);
            if (!cs)
                throw CiasConversionError(CiasConversionReason::MissingField, "capacitance",
                    "CiasCircuitConverter: capacitor '" + c.name + "' states no capacitance — "
                    "it has neither a manufacturerInfo.datasheetInfo (modelParams.cs or "
                    "electrical.capacitance) nor inputs.designRequirements.capacitance. "
                    "There is nothing here to simulate.");

            // Rs and Ls are IN SERIES with the element and Riso SHUNTS it, which is the
            // topology the vendor fits its numbers to. Each is emitted only if stated, so
            // a part with an ESR and no ESL gets the resistor and no inductor — the branch
            // degenerates to the ideal C exactly when nothing is known.
            std::string a = n1;
            if (rs) {
                const std::string mid = n1 + "__" + c.name + "_esr";
                body << "R" << c.name << "_esr " << a << " " << mid << " " << num(*rs) << "\n";
                a = mid;
            }
            if (ls) {
                const std::string mid = n1 + "__" + c.name + "_esl";
                body << "L" << c.name << "_esl " << a << " " << mid << " " << num(*ls) << "\n";
                a = mid;
            }
            body << "C" << c.name << " " << a << " " << n2 << " " << num(*cs) << "\n";
            if (riso)
                body << "R" << c.name << "_iso " << a << " " << n2 << " " << num(*riso) << "\n";
        }
        else if (d.contains("semiconductor")) {
            // Faithful emission of the device's SPICE .model card (carried verbatim in
            // spiceModel). No datasheet-derived fabrication; ngspice and LTspice consume
            // .model cards identically.
            const json& semi = d.at("semiconductor");
            std::string devKey;
            for (const char* k : {"diode", "mosfet", "igbt", "bjt"})
                if (semi.contains(k)) { devKey = k; break; }
            if (devKey.empty())
                throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "semiconductor",
                    "CiasCircuitConverter: semiconductor '" + c.name +
                    "' has no diode/mosfet/igbt/bjt body");
            const json& dev = semi.at(devKey);
            if (devKey == "mosfet") refuse_integrated_driver(dev, c.name);
            if (!dev.contains("spiceModel")) {
                // NO spiceModel → build the SPICE model from the device's electrical block (the ron/
                // vth/Vf SAS carries for an ideal OR a requirements-realized part), NOT from a per-part
                // SPICE .model card. The whole point of CIAS is to render circuits that need not carry
                // vendor models: an ideal switch emits MKF's canonical S-model; a realized part emits
                // the SAME S/D template parameterized by its resolved on-resistance / forward voltage.
                // A switch's on-resistance and threshold must be stated (MissingField otherwise). A REAL
                // vendor part carries a spiceModel and takes the faithful-.model path below.
                const json* elec = nullptr;
                if (dev.contains("manufacturerInfo") && dev.at("manufacturerInfo").is_object()
                    && dev.at("manufacturerInfo").contains("datasheetInfo")
                    && dev.at("manufacturerInfo").at("datasheetInfo").is_object()
                    && dev.at("manufacturerInfo").at("datasheetInfo").contains("electrical"))
                    elec = &dev.at("manufacturerInfo").at("datasheetInfo").at("electrical");
                // Absent stays absent (nullopt). A value that is PRESENT but resolves to no number (a
                // dimensionWithTolerance with no nominal/minimum/maximum, a string, ...) is refused with
                // InvalidValue naming the field: it is never dropped silently (e.g. a diode's TT from
                // reverseRecoveryTime, SAS switching times as dimensionWithTolerance, Alf ruling 218).
                // A {maximum}-only value resolves to that maximum (PEAS resolver, NOMINAL preference).
                auto optnum = [&](const char* key) -> std::optional<double> {
                    if (!elec || !elec->contains(key)) return std::nullopt;
                    const json& v = elec->at(key);
                    const bool resolvable = v.is_number()
                        || (v.is_object() && ((v.contains("nominal") && v.at("nominal").is_number())
                                              || (v.contains("minimum") && v.at("minimum").is_number())
                                              || (v.contains("maximum") && v.at("maximum").is_number())));
                    if (!resolvable)
                        throw CiasConversionError(CiasConversionReason::InvalidValue,
                            std::string("manufacturerInfo.datasheetInfo.electrical.") + key,
                            "CiasCircuitConverter: '" + c.name + "' electrical." + key +
                            " is present but has no numeric value (nominal/minimum/maximum)");
                    return PEAS::resolve_dimensional_values(v);
                };
                if (devKey == "mosfet") {
                    check_pins(c.name, "mosfet", {"drain", "gate", "source"});
                    const std::string model = "SW_" + c.name;
                    // vc-switch: Sxxx n+ n- nc+ nc- model, controlled by the gate-to-SOURCE voltage
                    // with the SAS channel's polarity (a real MOSFET's control), so a high-side switch
                    // must be driven relative to its own source:
                    //   nChannel: on when V(gate) - V(source) > Vt   -> control nodes (gate, source)
                    //   pChannel: on when V(gate) - V(source) < -|Vt| -> control nodes (source, gate),
                    //             threshold |Vt| (the catalogue prints a p-channel V_GS(th) negative).
                    const MosfetChannel ch = mosfet_channel(dev, d, c.name);
                    // On-resistance and gate threshold come only from the document. A bound part (it carries
                    // manufacturerInfo) is simulated with its own electrical block at every fidelity (SAS stamps
                    // it for an ideal or a bound switch); only a bare MOSFET (no part) takes its stated design
                    // values (Alf 2026-12-03). No constant stands in for an absent value: absent ->
                    // MissingField, unreadable -> InvalidValue.
                    const bool bound = dev.contains("manufacturerInfo");
                    const double ron = bound ? mosfet_switch_value(elec, "onResistance", c.name)
                                             : mosfet_design_value(d, "onResistance", c.name);
                    const double vth = bound ? mosfet_switch_value(elec, "gateThresholdVoltage", c.name)
                                             : mosfet_design_value(d, "gateThresholdVoltage", c.name);
                    const std::string gate = node_of(c.name, "gate"), source = node_of(c.name, "source");
                    body << "S" << c.name << " " << node_of(c.name, "drain") << " " << source << " ";
                    if (ch == MosfetChannel::N) body << gate << " " << source;
                    else                        body << source << " " << gate;
                    body << " " << model << "\n";
                    const double vt = (ch == MosfetChannel::N) ? vth : std::fabs(vth);
                    body << ".model " << model << " SW(Vt=" << num(vt) << " Vh=0.5 Ron="
                         << num(ron) << " Roff=1e6)\n";
                } else if (devKey == "diode") {
                    check_pins(c.name, "diode", {"anode", "cathode"});
                    const std::string model = "D_" + c.name;
                    body << "D" << c.name << " " << node_of(c.name, "anode") << " "
                         << node_of(c.name, "cathode") << " " << model << "\n";
                    // Saturation current so the forward drop ≈ Vf at its rated current (single
                    // exponential, N=1): IS = i0·exp(-Vf/Vt). Ideal diode (Vf=0.8334 @ 1 A) ⇒
                    // IS=1e-14 = MKF DIDEAL; a realized part uses its resolved Vf plus any parasitics.
                    // No forwardVoltage at all ⇒ the canonical DIDEAL constant directly.
                    // Junction capacitance: the bound part's datasheet value, else the design
                    // requirement, converted to CJO at the stated reverse bias (both branches: an
                    // ideal-forward diode with a design C_j still gets its capacitance).
                    const std::string cjParams = diode_junction_capacitance_params(elec, d, c.name);
                    // The forward card stated by the atom (SAS fits it to the part's V_F(I_F) curve, decision 10
                    // 2026-12-08 evening): datasheetInfo.modelParams {is, n, rs}, all three or none. It replaces
                    // the single-point IS below; C_j, TT and BV still come from electrical, as for every card.
                    const json* mp = nullptr;
                    if (dev.contains("manufacturerInfo") && dev.at("manufacturerInfo").is_object()) {
                        const json& mi = dev.at("manufacturerInfo");
                        if (mi.contains("datasheetInfo") && mi.at("datasheetInfo").is_object()
                            && mi.at("datasheetInfo").contains("modelParams"))
                            mp = &mi.at("datasheetInfo").at("modelParams");
                    }
                    // The breakdown card stated by the atom (SAS lowers a TVS to the SPICE breakdown-diode model, ruling
                    // 25, Alf 2026-12-10): datasheetInfo.modelParams {bv, ibv}, both or neither, BV the breakdown
                    // voltage at the current IBV. It replaces the BV read from electrical below, on every card.
                    std::string breakdown;
                    if (mp && (mp->contains("bv") || mp->contains("ibv"))) {
                        double p[2];
                        const char* keys[2] = {"bv", "ibv"};
                        for (int k = 0; k < 2; ++k) {
                            const std::string f = std::string("manufacturerInfo.datasheetInfo.modelParams.") + keys[k];
                            if (!mp->contains(keys[k]))
                                throw CiasConversionError(CiasConversionReason::MissingField, f,
                                    "CiasCircuitConverter: diode '" + c.name + "' states a breakdown in modelParams "
                                    "without " + keys[k] + " (bv and ibv come together)");
                            const json& x = mp->at(keys[k]);
                            if (!x.is_number() || !std::isfinite(x.get<double>()) || !(x.get<double>() > 0.0))
                                throw CiasConversionError(CiasConversionReason::InvalidValue, f,
                                    "CiasCircuitConverter: diode '" + c.name + "' modelParams." + keys[k] +
                                    " must be a positive finite number: " + x.dump());
                            p[k] = x.get<double>();
                        }
                        breakdown = " BV=" + num(p[0]) + " IBV=" + num(p[1]);
                    }
                    auto electricalBreakdown = [&](std::ostringstream& m) {
                        if (!breakdown.empty())                        m << breakdown;
                        else if (auto bv = optnum("breakdownVoltage")) m << " BV="  << num(*bv);
                        else if (auto rv = optnum("reverseVoltage"))   m << " BV="  << num(*rv);
                    };
                    std::optional<std::array<double, 3>> card;   // IS, N, RS
                    if (mp && (mp->contains("is") || mp->contains("n") || mp->contains("rs"))) {
                        std::array<double, 3> p{};
                        const char* keys[3] = {"is", "n", "rs"};
                        for (int k = 0; k < 3; ++k) {
                            const std::string f = std::string("manufacturerInfo.datasheetInfo.modelParams.") + keys[k];
                            if (!mp->contains(keys[k]))
                                throw CiasConversionError(CiasConversionReason::MissingField, f,
                                    "CiasCircuitConverter: diode '" + c.name + "' states a forward card in "
                                    "modelParams without " + keys[k] + " (is, n and rs come together)");
                            const json& x = mp->at(keys[k]);
                            if (!x.is_number() || !std::isfinite(x.get<double>()))
                                throw CiasConversionError(CiasConversionReason::InvalidValue, f,
                                    "CiasCircuitConverter: diode '" + c.name + "' modelParams." + keys[k] +
                                    " is not a finite number: " + x.dump());
                            p[k] = x.get<double>();
                        }
                        if (!(p[0] > 0.0) || !(p[1] > 0.0) || p[2] < 0.0)
                            throw CiasConversionError(CiasConversionReason::InvalidValue,
                                "manufacturerInfo.datasheetInfo.modelParams",
                                "CiasCircuitConverter: diode '" + c.name + "' modelParams needs is > 0, n > 0, "
                                "rs >= 0 (is " + num(p[0]) + ", n " + num(p[1]) + ", rs " + num(p[2]) + ")");
                        card = p;
                    }
                    if (card) {
                        std::ostringstream m;
                        m << ".model " << model << " D(IS=" << num((*card)[0]) << " N=" << num((*card)[1])
                          << " RS=" << num((*card)[2]) << cjParams;
                        if (auto trr = optnum("reverseRecoveryTime"))  m << " TT="  << num(*trr);
                        electricalBreakdown(m);
                        m << ")";
                        body << m.str() << "\n";
                    } else if (auto vf = optnum("forwardVoltage")) {
                        const double Vt = 0.025852;   // ngspice 27 °C thermal voltage
                        // The test current belongs to the forward voltage: a Vf without its I_F is not a
                        // point on the curve, and no assumed current stands in for it (MissingField).
                        // (A present-but-unresolvable forwardVoltageAt is refused inside optnum, InvalidValue.)
                        const auto i0opt = optnum("forwardVoltageAt");
                        if (!i0opt)
                            throw CiasConversionError(CiasConversionReason::MissingField,
                                "manufacturerInfo.datasheetInfo.electrical.forwardVoltageAt",
                                "CiasCircuitConverter: diode '" + c.name + "' states a forwardVoltage without "
                                "the forwardVoltageAt current it was measured at (no assumed current stands in)");
                        const double i0 = *i0opt;
                        const double isat = i0 * std::exp(-*vf / Vt);
                        std::ostringstream m;
                        m << ".model " << model << " D(IS=" << num(isat) << " N=1 RS=1e-6" << cjParams;
                        if (auto trr = optnum("reverseRecoveryTime"))  m << " TT="  << num(*trr);
                        electricalBreakdown(m);
                        m << ")";
                        body << m.str() << "\n";
                    } else {
                        body << ".model " << model << " D(IS=1e-14 N=1 RS=1e-6" << cjParams << breakdown << ")\n";
                    }
                } else if (devKey == "bjt") {
                    check_pins(c.name, "bjt", {"collector", "base", "emitter"});
                    body << "Q" << c.name << " " << node_of(c.name, "collector") << " "
                         << node_of(c.name, "base") << " " << node_of(c.name, "emitter")
                         << " Q_" << c.name << "\n";
                    body << bjt_model_card("Q_" + c.name, dev, d, c.name) << "\n";
                } else {
                    throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "semiconductor." + devKey + ".spiceModel",
                        "CiasCircuitConverter: model-less emission for '" + c.name + "' (" + devKey +
                        ") is not supported — only mosfet/diode/bjt have a model-less realization; an igbt "
                        "must carry a spiceModel");
                }
            } else {
                const json& sm = dev.at("spiceModel");
                const std::string mtype = sm.at("modelType").get<std::string>();
                const std::string model = "MODEL_" + c.name;

                if (devKey == "diode") {
                    check_pins(c.name, "diode", {"anode", "cathode"});
                    body << "D" << c.name << " " << node_of(c.name, "anode") << " "
                         << node_of(c.name, "cathode") << " " << model << "\n";
                } else if (devKey == "bjt") {
                    check_pins(c.name, "bjt", {"collector", "base", "emitter"});
                    body << "Q" << c.name << " " << node_of(c.name, "collector") << " "
                         << node_of(c.name, "base") << " " << node_of(c.name, "emitter")
                         << " " << model << "\n";
                } else if (devKey == "mosfet") {
                    check_pins(c.name, "mosfet", {"drain", "gate", "source"});
                    std::string mt = mtype;
                    std::transform(mt.begin(), mt.end(), mt.begin(), ::tolower);
                    body << "M" << c.name << " " << node_of(c.name, "drain") << " "
                         << node_of(c.name, "gate") << " " << node_of(c.name, "source");
                    // VDMOS (the LTspice power-FET model, supported by ngspice too) is a
                    // 3-terminal model: a 4th (bulk) node makes the card invalid.
                    if (mt != "vdmos")
                        body << " " << node_of(c.name, "source");
                    body << " " << model << "\n";
                } else {
                    throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "semiconductor." + devKey,
                        "CiasCircuitConverter: IGBT primitive emit not supported for '" + c.name + "'");
                }

                body << ".model " << model << " " << mtype;
                if (sm.contains("parameters") && sm.at("parameters").is_object()
                    && !sm.at("parameters").empty()) {
                    body << "(";
                    for (auto it = sm.at("parameters").begin(); it != sm.at("parameters").end(); ++it) {
                        const json& val = it.value();
                        body << it.key() << "=";
                        if (val.is_number()) body << num(val.get<double>());
                        else if (val.is_string()) body << val.get<std::string>();
                        else body << val.dump();
                        body << " ";
                    }
                    body << ")";
                }
                body << "\n";
            }
        }
        else if (d.contains("magnetic")) {
            const json& mag = d.at("magnetic");
            // The requirement is OPTIONAL here, and reading it unconditionally is what
            // made every catalogue magnetic unlowerable: a TAS magnetic is
            // {magnetic:{manufacturerInfo}} with no `inputs` at all, so d.at("inputs")
            // threw json::out_of_range before either emission path was reached — even
            // for a part carrying a complete MKF subcircuit, which needs no requirement
            // whatsoever. And it threw naming neither the component nor the field.
            const json* dr = nullptr;
            if (d.contains("inputs") && d.at("inputs").is_object() &&
                d.at("inputs").contains("designRequirements") &&
                d.at("inputs").at("designRequirements").is_object())
                dr = &d.at("inputs").at("designRequirements");
            size_t nsec = 0;
            if (dr && dr->contains("turnsRatios")) nsec = dr->at("turnsRatios").size();
            {
                std::set<std::string> allowed = {"primary_start", "primary_end"};
                for (size_t i = 1; i <= nsec; ++i) {
                    allowed.insert("secondary" + std::to_string(i) + "_start");
                    allowed.insert("secondary" + std::to_string(i) + "_end");
                }
                check_pins(c.name, "magnetic", allowed);
            }
            // MKF_MODEL path: the part carries a pre-fitted MKF-exported SPICE subcircuit
            // (real winding Rdc + AC-resistance ladder + magnetizing L + leakage coupling).
            // The assembler hoists the .subckt definition; here we emit only the X instance.
            //
            // WHERE THE FIELD LIVES (ABT #947). This used to read
            // magnetic.modelOutputs.spiceSubcircuit -- a key the MAS magnetic schema FORBIDS
            // (additionalProperties: false), which made this whole path unreachable from
            // schema-valid data: the only documents that could take it were invalid ones. The
            // legal home is the PEAS component's own `outputs` -- "Computed results (losses,
            // thermal, impedance, etc.)", explicitly open -- and a pre-fitted subcircuit is
            // exactly a computed result. Verified: a PEAS magnetic part carrying
            // outputs.spiceSubcircuit validates with zero errors against the full PEAS+MAS
            // registry. Only the OBJECT form of outputs is consulted: the array form is
            // per-operating-point results, and a subcircuit is not per-operating-point.
            // No migration concern: zero shipped circuits carry the old key (it never could
            // validate), and this converter was its only reader.
            if (mag.contains("modelOutputs"))
                throw CiasConversionError(CiasConversionReason::InvalidValue, "magnetic.modelOutputs",
                    "CiasCircuitConverter: magnetic '" + c.name + "' carries modelOutputs, a key "
                    "the MAS magnetic schema forbids; the spiceSubcircuit reference moved to the "
                    "PEAS component's outputs (ABT #947)");
            if (d.contains("outputs") && d.at("outputs").is_object()
                    && d.at("outputs").contains("spiceSubcircuit")) {
                const json& sk = d.at("outputs").at("spiceSubcircuit");
                // Each winding enters the subcircuit through a 0 V sense source. Inside an X
                // instance ngspice exposes no branch current, so without it a simulation could not
                // report the winding currents of a real magnetic at all. The sources are named like
                // the ideal path's winding inductors (L<name>_pri / L<name>_sec<n>) with a _sense
                // suffix, so a consumer finding a winding by that name finds it on either path. A
                // 0 V source adds no drop: the circuit is unchanged.
                auto sensed = [&](const std::string& pin, const std::string& winding) {
                    const std::string outer = node_of(c.name, pin);
                    const std::string inner = outer + "__" + c.name + "_" + winding + "_sense";
                    body << "VL" << c.name << "_" << winding << "_sense " << outer << " " << inner << " 0\n";
                    return inner;
                };
                std::string ports = sensed("primary_start", "pri") + " " + node_of(c.name, "primary_end");
                for (size_t i = 0; i < nsec; ++i) {
                    const std::string idx = std::to_string(i + 1);
                    ports += " " + sensed("secondary" + idx + "_start", "sec" + idx) + " " +
                             node_of(c.name, "secondary" + idx + "_end");
                }
                body << "X" << c.name << " " << ports << " " << sk.at("reference").get<std::string>() << "\n";
            }
            // DATASHEET path: a real two-terminal inductor, from what the part states.
            // Between the fitted MKF subcircuit above and the ideal L below, and it is the
            // tier a catalogue part actually lands in — 74438356010 states 1 uH, 12 mOhm of
            // winding resistance and a 60 MHz self-resonance, and every one of those was
            // being thrown away for an ideal inductor that never resonates and never loses
            // anything.
            //
            // Only for a two-terminal part (nsec == 0). A transformer's coupling is not
            // derivable from one winding's datasheet block, so a multi-winding part falls
            // through to the requirement path rather than being guessed at.
            //
            // MKF remains where magnetics are COMPUTED. Nothing here computes a magnetic
            // quantity: it renders measured datasheet values into cards, and derives only
            // the self-capacitance implied by the part's own stated resonance,
            // Cp = 1/((2*pi*f)^2*L), which is the two-terminal resonance identity and not
            // magnetics.
            else if (nsec == 0 && ds_inductance(mag)) {
                const json* el = ds_electrical(mag);
                const double L = *ds_inductance(mag);
                const std::string np = node_of(c.name, "primary_start");
                const std::string nn = node_of(c.name, "primary_end");
                std::optional<double> rdc = ds_num(el, "dcResistance");
                std::optional<double> srf = ds_num(el, "selfResonantFrequency");
                std::vector<std::pair<double, double>> psi = flux_table(el, L);

                // node chain: np --Rdc--> a --L--> nn, with Cp across the whole part
                std::string a = np;
                if (rdc) {
                    const std::string mid = np + "__" + c.name + "_rdc";
                    body << "R" << c.name << "_rdc " << a << " " << mid << " " << num(*rdc) << "\n";
                    a = mid;
                }
                if (psi.size() >= 2) {
                    // A measured L(I) curve, rendered as a flux table: Psi(i) is the
                    // trapezoidal integral of the part's own inductancePoints, mirrored odd
                    // so the inductor behaves identically in both directions (an even Psi
                    // would GENERATE energy on the negative half — see the behavioral note).
                    std::ostringstream tbl;
                    for (size_t i = 0; i < psi.size(); ++i)
                        tbl << (i ? ", " : "") << num(psi[i].first) << ", " << num(psi[i].second);
                    if (dialect == SpiceDialect::Ltspice) {
                        body << "L" << c.name << " " << a << " " << nn
                             << " Flux=table(x, " << tbl.str() << ")\n";
                    } else {
                        // The flux linkage is held on a real capacitor through a scaled aux node in
                        // Norton form (emit_implicit_state), not V=ddt(pwl(...)): ngspice's ddt() is an
                        // explicit, lagged finite difference with no Jacobian entry. S = 1/L_max, L_max =
                        // the largest segment slope dPsi/di of the table (the aux node then moves in
                        // amperes no faster than the winding current; Cpsi = L_max); Psi(0) = 0 by
                        // construction of the odd table.
                        double lMax = 0.0;
                        for (size_t k = 1; k < psi.size(); ++k)
                            lMax = std::max(lMax, (psi[k].second - psi[k - 1].second) / (psi[k].first - psi[k - 1].first));
                        if (!(lMax > 0.0) || !std::isfinite(lMax))
                            throw CiasConversionError(CiasConversionReason::InvalidValue, "inductancePoints",
                                "CiasCircuitConverter: magnetic '" + c.name + "' flux table has no positive "
                                "finite segment inductance (largest " + num(lMax) + " H)");
                        const double scale = 1.0 / lMax;   // A per Wb
                        emit_implicit_state(body, c.name, a, nn,
                                            "pwl(" + state_own_current(c.name, true, scale) + ", " + tbl.str() + ")",
                                            scale, 0.0, true);
                    }
                } else {
                    body << "L" << c.name << " " << a << " " << nn << " " << num(L) << "\n";
                }
                // The self-resonance the part states. Absent SRF -> no capacitor, rather
                // than an inductor asserted to resonate nowhere.
                if (srf && *srf > 0) {
                    const double cp = 1.0 / (4.0 * 3.14159265358979323846 *
                                             3.14159265358979323846 * (*srf) * (*srf) * L);
                    body << "C" << c.name << "_cp " << np << " " << nn << " " << num(cp) << "\n";
                }
            }
            else {
                // Ideal path: one L per winding + pairwise K coupling.
                if (!dr || !dr->contains("magnetizingInductance"))
                    throw CiasConversionError(CiasConversionReason::MissingField, "inductance",
                        "CiasCircuitConverter: magnetic '" + c.name + "' states no inductance — "
                        "it carries no outputs.spiceSubcircuit (a fitted MKF model), no "
                        "manufacturerInfo.datasheetInfo.electrical inductance, and no "
                        "inputs.designRequirements.magnetizingInductance. There is nothing "
                        "here to simulate.");
                const double lp = resolved_at(d, {"inputs", "designRequirements", "magnetizingInductance"},
                                              "magnetic " + c.name);
                if (lp <= 0.0)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "magnetizingInductance",
                        "CiasCircuitConverter: magnetic '" + c.name +
                        "' has non-positive magnetizingInductance " + num(lp));
                std::vector<double> ratios;
                if (const json* tr = (d.at("inputs").at("designRequirements").contains("turnsRatios")
                                      ? &d.at("inputs").at("designRequirements").at("turnsRatios")
                                      : nullptr)) {
                    for (const auto& e : *tr)
                        ratios.push_back(resolved_leaf(e, "turns ratio of magnetic " + c.name));
                }
                // A pure-ideal inductor makes LTspice's mutual-inductance matrix
                // ill-conditioned (singular at k=1, near-singular otherwise) — a small
                // uncoupled winding beside a k=1 pair yields garbage |Z| (100s of %). The
                // real winding resistance normally regularizes it, but here DCR lives in a
                // sibling R (for losslessness/composability), leaving the L ideal. Emit a
                // negligible native Rser (1e-9 Ω ≪ any real DCR) purely as a numerical
                // regularizer. LTspice-only: ngspice has no L Rser= (and caps k already).
                const std::string lReg =
                    (dialect == SpiceDialect::Ltspice && circuitHasCoupling) ? " Rser=1e-9" : "";
                std::vector<std::string> indNames;
                const std::string lpri = "L" + c.name + "_pri";
                body << lpri << " " << node_of(c.name, "primary_start") << " "
                     << node_of(c.name, "primary_end") << " " << num(lp) << lReg << "\n";
                indNames.push_back(lpri);

                for (size_t i = 0; i < ratios.size(); ++i) {
                    if (ratios[i] == 0.0)
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "turnsRatios",
                            "CiasCircuitConverter: zero turns ratio in magnetic " + c.name);
                    const double ls = lp / (ratios[i] * ratios[i]);
                    const std::string idx = std::to_string(i + 1);
                    const std::string lsec = "L" + c.name + "_sec" + idx;
                    body << lsec << " " << node_of(c.name, "secondary" + idx + "_start") << " "
                         << node_of(c.name, "secondary" + idx + "_end") << " " << num(ls) << lReg << "\n";
                    indNames.push_back(lsec);
                }

                // Coupling derives from per-winding leakage inductance: Lleak_i = Lp*(1-k_i^2),
                // referred to the primary, so k_i = sqrt(1 - Lleak_i/Lp). Absent leakage means
                // ideal (k=1). ngspice cannot solve k==1 (singular mutual matrix), so the EMITTED
                // value is capped just below unity (a simulator workaround, not a data default).
                const json& mdr = d.at("inputs").at("designRequirements");
                std::vector<double> kToPri(indNames.size(), 1.0);  // index 0 = primary
                if (mdr.contains("leakageInductance") && mdr.at("leakageInductance").is_array()) {
                    const json& lks = mdr.at("leakageInductance");
                    for (size_t i = 0; i < lks.size() && i + 1 < kToPri.size(); ++i) {
                        const double lk = resolved_leaf(lks[i], "leakage inductance of magnetic " + c.name);
                        if (lk < 0.0)
                            throw CiasConversionError(CiasConversionReason::InvalidValue, "leakageInductance",
                                "CiasCircuitConverter: negative leakage inductance in magnetic " + c.name);
                        if (lk >= lp)
                            throw CiasConversionError(CiasConversionReason::InvalidValue, "leakageInductance",
                                "CiasCircuitConverter: leakage inductance >= magnetizing inductance "
                                "in magnetic '" + c.name + "' (" + num(lk) + " >= " + num(lp) +
                                ") — corrupt data");
                        kToPri[i + 1] = std::sqrt(1.0 - lk / lp);
                    }
                }
                // The "<name>_<ij>" naming below concatenates the two winding indices without
                // a separator, so it is only unambiguous while both are single digits. At ten
                // windings KT1_112 could mean (1,12) or (11,2) — and two distinct pairs can
                // then collide on ONE SPICE element name, which does not error: the later card
                // silently replaces the earlier one and two windings end up uncoupled or
                // wrongly coupled. Refuse instead. The name format is a fixed contract with
                // Kirchhoff's decks and equivalence tests, so the bound is what gives rather
                // than the spelling. (ABT #766, where unifying the two conventions in this
                // file is proposed as the real fix.)
                if (indNames.size() > 10)
                    throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "turnsRatios",
                        "CiasCircuitConverter: magnetic '" + c.name + "' has " +
                        std::to_string(indNames.size()) +
                        " windings; the K-card name format '<name>_<ij>' concatenates winding "
                        "indices and is ambiguous beyond ten, where two winding pairs would "
                        "collide on one element name and silently mis-couple (ABT #766)");
                for (size_t i = 0; i < indNames.size(); ++i)
                    for (size_t j = i + 1; j < indNames.size(); ++j) {
                        // sec-sec coupling goes through the shared primary path: k_ij = k_i*k_j.
                        double kij = (i == 0) ? kToPri[j] : kToPri[i] * kToPri[j];
                        double kEmit = (dialect == SpiceDialect::Ltspice) ? kij : std::min(kij, 0.999999);
                        // Mutual-coupling name keeps the established "<name>_<ij>" deck format (winding
                        // indices concatenated), e.g. KT1_01 for the primary↔secondary1 pair — the
                        // stable contract Kirchhoff's decks and equivalence tests are written against.
                        body << "K" << c.name << "_" << i << j << " " << indNames[i] << " "
                             << indNames[j] << " " << num(kEmit) << "\n";
                    }
            }
        }
        else if (d.contains("analog")) {
            const json& aas = d.at("analog");
            // Realization of an AAS analog block requires its `behavioral` model. A datasheet-only
            // part must NOT silently become a fabricated ideal block (no-fallbacks rule).
            auto behavioral_of = [&](const json& blk, const char* kind) -> const json& {
                if (!blk.contains("behavioral") || !blk.at("behavioral").is_object())
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral",
                        "CiasCircuitConverter: analog " + std::string(kind) + " '" + c.name +
                        "' has no behavioral block — cannot realize a datasheet-only part as an "
                        "ideal element");
                return blk.at("behavioral");
            };
            auto required = [&](const json& b, const char* key, const char* kind) -> double {
                if (!b.contains(key))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral." + std::string(key),
                        "CiasCircuitConverter: analog " + std::string(kind) + " '" + c.name +
                        "' behavioral block is missing required '" + key + "'");
                return resolved_leaf(b.at(key), std::string(key) + " of " + c.name);
            };
            auto optional_with_documented_default = [&](const json& b, const char* key,
                                                        double documented) -> double {
                if (!b.contains(key)) return documented;
                return resolved_leaf(b.at(key), std::string(key) + " of " + c.name);
            };

            if (aas.contains("comparator")) {
                check_pins(c.name, "comparator", {"inPlus", "inMinus", "out"});
                const json& b = behavioral_of(aas.at("comparator"), "comparator");
                const double vHigh = required(b, "outputHigh", "comparator");
                const double vLow  = required(b, "outputLow", "comparator");
                // threshold: trip point of out = (V+ - V- > threshold); absent = 0 per the
                // schema's stated semantics. hysteresis: documented "0 (or absent) is ideal".
                const double thr  = optional_with_documented_default(b, "threshold", 0.0);
                const double hyst = optional_with_documented_default(b, "hysteresis", 0.0);
                if (hyst < 0.0)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.hysteresis",
                        "CiasCircuitConverter: comparator '" + c.name + "' has negative hysteresis");
                const std::string inP = node_of(c.name, "inPlus");
                const std::string inN = node_of(c.name, "inMinus");
                const std::string out = node_of(c.name, "out");
                const std::string hiRail = c.name + "__vh";
                const std::string loRail = (vLow != 0.0) ? (c.name + "__vl") : "0";
                const std::string model  = "CMP_" + c.name;
                body << "V" << c.name << "_vh " << hiRail << " 0 " << num(vHigh) << "\n";
                if (vLow != 0.0) body << "V" << c.name << "_vl " << loRail << " 0 " << num(vLow) << "\n";
                body << "S" << c.name << " " << out << " " << hiRail << " " << inP << " " << inN
                     << " " << model << "\n";
                body << "R" << c.name << "_pd " << out << " " << loRail << " 1k\n";
                body << ".model " << model << " SW(Vt=" << num(thr) << " Vh=" << num(hyst)
                     << " Ron=1 Roff=1e9)\n";
            }
            else if (aas.contains("multiplier")) {
                check_pins(c.name, "multiplier", {"inA", "inB", "out"});
                const json& b = behavioral_of(aas.at("multiplier"), "multiplier");
                const double gain = required(b, "gain", "multiplier");
                const std::string inA = node_of(c.name, "inA");
                const std::string inB = node_of(c.name, "inB");
                const std::string out = node_of(c.name, "out");
                body << "B" << c.name << " " << out << " 0 V=" << num(gain) << "*V(" << inA << ")*V("
                     << inB << ")\n";
            }
            else if (aas.contains("summer")) {
                check_pins(c.name, "summer", {"inA", "inB", "out"});
                const json& b = behavioral_of(aas.at("summer"), "summer");
                const double gA = required(b, "gainA", "summer");
                const double gB = required(b, "gainB", "summer");
                const std::string inA = node_of(c.name, "inA");
                const std::string inB = node_of(c.name, "inB");
                const std::string out = node_of(c.name, "out");
                body << "B" << c.name << " " << out << " 0 V=" << num(gA) << "*V(" << inA << ")+"
                     << num(gB) << "*V(" << inB << ")\n";
            }
            else if (aas.contains("integrator")) {
                check_pins(c.name, "integrator", {"in", "out"});
                const json& b = behavioral_of(aas.at("integrator"), "integrator");
                const double gain = required(b, "gain", "integrator");
                // initial: "Initial output value (at t=0)" — absent = 0, matching the SPICE
                // IC default. reference: "Setpoint subtracted from the input" — absent = 0.
                const double initial = optional_with_documented_default(b, "initial", 0.0);
                const double ref     = optional_with_documented_default(b, "reference", 0.0);
                std::optional<double> lo, hi;
                if (b.contains("outputLow"))  lo = resolved_leaf(b.at("outputLow"),  "outputLow of "  + c.name);
                if (b.contains("outputHigh")) hi = resolved_leaf(b.at("outputHigh"), "outputHigh of " + c.name);
                if (lo && hi && *lo >= *hi)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.outputLow",
                        "CiasCircuitConverter: integrator '" + c.name + "' clamp outputLow >= outputHigh");
                const std::string in   = node_of(c.name, "in");
                const std::string out  = node_of(c.name, "out");
                const std::string raw  = c.name + "__raw";
                const std::string vr = "V(" + raw + ")";
                body << "B" << c.name << "_i 0 " << raw << " I=" << num(gain) << "*(V(" << in << ")-("
                     << num(ref) << "))";
                if (lo || hi) {
                    // Anti-windup: bleed the integrator state back toward the active clamp.
                    // kAw is a realization constant of the ideal-block model (fast bleed), not
                    // schema data.
                    const double kAw = 1e4;
                    body << "-" << num(kAw) << "*(";
                    bool first = true;
                    if (hi) {
                        body << "(" << tern(vr + ">(" + num(*hi) + ")", vr + "-(" + num(*hi) + ")", "0") << ")";
                        first = false;
                    }
                    if (lo) {
                        if (!first) body << "+";
                        body << "(" << tern(vr + "<(" + num(*lo) + ")", vr + "-(" + num(*lo) + ")", "0") << ")";
                    }
                    body << ")";
                }
                body << "\n";
                body << "C" << c.name << "_int " << raw << " 0 1 IC=" << num(initial) << "\n";
                std::string clampExpr = vr;
                if (hi) clampExpr = tern(vr + ">(" + num(*hi) + ")", num(*hi), clampExpr);
                if (lo) clampExpr = tern(vr + "<(" + num(*lo) + ")", num(*lo), clampExpr);
                body << "B" << c.name << " " << out << " 0 V=" << clampExpr << "\n";
            }
            else if (aas.contains("sampleHold")) {
                // Ideal S/H (AAS sampleHold behavioral, PEAS-RFC 0001 §5.2/§7): one canonical
                // template per mode — ideal switch + 1 nF hold capacitor + unity E-buffer.
                // trackWhileActive closes the switch while the trigger condition holds;
                // sampleOnEdge derives a narrow (~7 ns) sampling pulse from an edge-detect RC
                // (tau 10 ns) so the 1 ns switch+cap tracking constant settles within it.
                check_pins(c.name, "sampleHold", {"in", "trg", "out"});
                const json& b = behavioral_of(aas.at("sampleHold"), "sampleHold");
                auto required_str = [&](const char* key) -> std::string {
                    if (!b.contains(key) || !b.at(key).is_string())
                        throw CiasConversionError(CiasConversionReason::MissingField, "behavioral." + std::string(key),
                            "CiasCircuitConverter: analog sampleHold '" + c.name +
                            "' behavioral block is missing required '" + std::string(key) + "'");
                    return b.at(key).get<std::string>();
                };
                const std::string mode     = required_str("mode");
                const std::string polarity = required_str("polarity");
                const double thr = required(b, "threshold", "sampleHold");
                if (polarity != "activeHigh" && polarity != "activeLow")
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.polarity",
                        "CiasCircuitConverter: sampleHold '" + c.name + "' has unknown polarity '" +
                        polarity + "' (expected activeHigh/activeLow)");
                const std::string in   = node_of(c.name, "in");
                const std::string trg  = node_of(c.name, "trg");
                const std::string out  = node_of(c.name, "out");
                const std::string hold = c.name + "__hold";
                const std::string ctl  = c.name + "__ctl";
                const std::string model = "SHM_" + c.name;
                // Trigger condition, polarity-normalised to "active = 1".
                const std::string actCond = "V(" + trg + ")" + (polarity == "activeHigh" ? ">" : "<")
                                          + "(" + num(thr) + ")";
                if (mode == "trackWhileActive") {
                    body << "B" << c.name << "_ctl " << ctl << " 0 V=" << tern(actCond, "1", "0") << "\n";
                } else if (mode == "sampleOnEdge") {
                    const std::string lvl  = c.name + "__lvl";
                    const std::string lvld = c.name + "__lvld";
                    body << "B" << c.name << "_lvl " << lvl << " 0 V=" << tern(actCond, "1", "0") << "\n";
                    body << "R" << c.name << "_ed " << lvl << " " << lvld << " 10\n";
                    body << "C" << c.name << "_ed " << lvld << " 0 1n\n";
                    body << "B" << c.name << "_ctl " << ctl << " 0 V="
                         << tern("V(" + lvl + ")-V(" + lvld + ")>0.5", "1", "0") << "\n";
                } else {
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.mode",
                        "CiasCircuitConverter: sampleHold '" + c.name + "' has unknown mode '" +
                        mode + "' (expected trackWhileActive/sampleOnEdge)");
                }
                body << "S" << c.name << " " << in << " " << hold << " " << ctl << " 0 " << model << "\n";
                body << "C" << c.name << "_hold " << hold << " 0 1n\n";
                body << "E" << c.name << " " << out << " 0 " << hold << " 0 1\n";
                // Vt/Vh (not Von/Voff): ngspice-42 ignores Von/Voff on SW models; Vt/Vh is the
                // form both dialects accept (same precedent as the comparator emission).
                body << ".model " << model << " SW(Vt=0.5 Vh=0.2 Ron=1 Roff=1e9)\n";
            }
            else {
                throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "analog",
                    "CiasCircuitConverter: analog '" + c.name +
                    "' block type not supported (comparator/multiplier/summer/integrator/"
                    "sampleHold only)");
            }
        }
        else if (d.contains("timeBase")) {
            // TDAS time-base atoms (PEAS-RFC 0001 §7): oscillator / timer / latch. Realization
            // requires the family's `behavioral` block — a datasheet-only orderable part must
            // NOT silently become a fabricated ideal block (no-fallbacks rule). Each canonical
            // subcircuit below is ONE template; only parameter values vary per call.
            const json& tb = d.at("timeBase");
            std::string famKey;
            for (const char* k : {"oscillator", "timer", "latch"})
                if (tb.contains(k)) { famKey = k; break; }
            if (famKey.empty())
                throw CiasConversionError(CiasConversionReason::UnsupportedDevice, "timeBase",
                    "CiasCircuitConverter: timeBase '" + c.name +
                    "' has no oscillator/timer/latch family");
            const json& fam = tb.at(famKey);
            if (!fam.contains("behavioral") || !fam.at("behavioral").is_object())
                throw CiasConversionError(CiasConversionReason::MissingField, "behavioral",
                    "CiasCircuitConverter: timeBase " + famKey + " '" + c.name +
                    "' has no behavioral block — cannot realize a datasheet-only part as an "
                    "ideal element");
            const json& b = fam.at("behavioral");
            auto required = [&](const char* key) -> double {
                if (!b.contains(key))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral." + std::string(key),
                        "CiasCircuitConverter: timeBase " + famKey + " '" + c.name +
                        "' behavioral block is missing required '" + key + "'");
                return resolved_leaf(b.at(key), std::string(key) + " of " + c.name);
            };
            auto required_str = [&](const char* key) -> std::string {
                if (!b.contains(key) || !b.at(key).is_string())
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral." + std::string(key),
                        "CiasCircuitConverter: timeBase " + famKey + " '" + c.name +
                        "' behavioral block is missing required '" + std::string(key) + "'");
                return b.at(key).get<std::string>();
            };
            const double kTwoPi = 2.0 * std::acos(-1.0);

            if (famKey == "oscillator") {
                const bool vco = b.contains("frequencyControl");
                {
                    std::set<std::string> allowed = {"outPlus", "outMinus"};
                    if (vco) { allowed.insert("ctrlPlus"); allowed.insert("ctrlMinus"); }
                    check_pins(c.name, "oscillator", allowed);
                }
                const std::string shape = required_str("shape");
                const double f0  = required("frequency");
                const double amp = required("amplitude");
                const double off = required("offset");
                if (f0 <= 0.0)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.frequency",
                        "CiasCircuitConverter: oscillator '" + c.name + "' has non-positive frequency");
                if (amp <= 0.0)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.amplitude",
                        "CiasCircuitConverter: oscillator '" + c.name + "' has non-positive amplitude");
                if (shape != "sawtooth" && shape != "triangle" && shape != "square" && shape != "sine")
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.shape",
                        "CiasCircuitConverter: oscillator '" + c.name + "' has unknown shape '" +
                        shape + "' (expected sawtooth/triangle/square/sine)");
                if (shape == "square" && !b.contains("dutyCycle"))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.dutyCycle",
                        "CiasCircuitConverter: oscillator '" + c.name +
                        "' behavioral block is missing required 'dutyCycle' (shape=square)");
                if (shape != "square" && b.contains("dutyCycle"))
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.dutyCycle",
                        "CiasCircuitConverter: oscillator '" + c.name +
                        "' has dutyCycle but shape is not 'square'");
                double duty = 0.0;
                if (shape == "square") {
                    duty = resolved_leaf(b.at("dutyCycle"), "dutyCycle of " + c.name);
                    if (duty <= 0.0 || duty >= 1.0)
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.dutyCycle",
                            "CiasCircuitConverter: oscillator '" + c.name +
                            "' dutyCycle must lie in (0, 1)");
                }
                // phase: absent = the waveform origin (a documented convention of the schema,
                // not a silent numeric default).
                const double phase = b.contains("phase")
                    ? resolved_leaf(b.at("phase"), "phase of " + c.name) : 0.0;
                const std::string outP = node_of(c.name, "outPlus");
                const std::string outM = node_of(c.name, "outMinus");

                if (!vco) {
                    // Fixed frequency -> native independent source. Span convention:
                    // offset..offset+amplitude (saw/tri/square), offset±amplitude (sine);
                    // phase becomes a time delay td = phase/(2*pi*f0). eps = period/1000 is
                    // the ideal-edge realization constant of the template.
                    const double period = 1.0 / f0;
                    const double td  = phase / (kTwoPi * f0);
                    const double eps = period * 1e-3;
                    if (shape == "sine") {
                        body << "V" << c.name << " " << outP << " " << outM << " "
                             << (dialect == SpiceDialect::Ltspice ? "SINE(" : "SIN(")
                             << num(off) << " " << num(amp) << " " << num(f0) << " "
                             << num(td) << ")\n";
                    } else {
                        double tr, tf, pw;
                        if (shape == "sawtooth")      { tr = period - eps; tf = eps; pw = 0.0; }
                        else if (shape == "triangle") { tr = period / 2.0; tf = period / 2.0; pw = 0.0; }
                        else /* square */             { tr = eps; tf = eps; pw = duty * period; }
                        // The times in full precision: tr + tf must be the period. Rounded to 10 digits the
                        // ramp ends a fraction of a femtosecond beside the period edge; ngspice keeps both as
                        // breakpoints, starts with a tenth of the gap (3e-17 s) and cannot converge there.
                        body << "V" << c.name << " " << outP << " " << outM << " PULSE("
                             << num(off) << " " << num(off + amp) << " " << num17(td) << " "
                             << num17(tr) << " " << num17(tf) << " " << num17(pw) << " "
                             << num17(period) << ")\n";
                    }
                } else {
                    // VCO -> canonical phase-accumulator template: behavioral current source
                    // charging a 1 F capacitor with I = f(t) = max(0, f0 + gain*v(ctrl)) (the
                    // clamp: negative instantaneous frequency is meaningless), so V(ph) counts
                    // elapsed CYCLES; the shaping B-source wraps it with floor(). Initial
                    // phase enters as the capacitor IC in cycles (phase/(2*pi)).
                    const json& fc = b.at("frequencyControl");
                    if (!fc.contains("gain"))
                        throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.frequencyControl.gain",
                            "CiasCircuitConverter: oscillator '" + c.name +
                            "' frequencyControl is missing required 'gain'");
                    const double gain = resolved_leaf(fc.at("gain"), "frequencyControl.gain of " + c.name);
                    const std::string cp = node_of(c.name, "ctrlPlus");
                    const std::string cn = node_of(c.name, "ctrlMinus");
                    const std::string ph = c.name + "__ph";
                    const std::string wr = "(V(" + ph + ")-floor(V(" + ph + ")))";
                    body << "B" << c.name << "_f 0 " << ph << " I=max(0,(" << num(f0) << ")+("
                         << num(gain) << ")*V(" << cp << "," << cn << "))\n";
                    body << "C" << c.name << "_ph " << ph << " 0 1 IC=" << num(phase / kTwoPi) << "\n";
                    std::string expr;
                    if (shape == "sawtooth")
                        expr = "(" + num(off) + ")+(" + num(amp) + ")*" + wr;
                    else if (shape == "triangle")
                        expr = "(" + num(off) + ")+(" + num(amp) + ")*(1-2*abs(" + wr + "-0.5))";
                    else if (shape == "square")
                        expr = tern(wr + "<(" + num(duty) + ")", num(off + amp), num(off));
                    else /* sine */
                        expr = "(" + num(off) + ")+(" + num(amp) + ")*sin(2*pi*" + wr + ")";
                    body << "B" << c.name << " " << outP << " " << outM << " V=" << expr << "\n";
                }
            }
            else if (famKey == "latch") {
                // Canonical self-holding template: a B-source computes the next state from
                // set/reset and the 1 ns-RC-delayed state node itself; dominance decides the
                // ternary NESTING order (the dominant input's check comes first). The output
                // B-source maps state 0/1 linearly onto outputLow/outputHigh.
                // The hold branch is REGENERATIVE (V(q)>0.5 ? 1 : 0), not the analog V(q): a
                // real SR latch is bistable, so a set/reset that releases before the RC has
                // finished its transition (e.g. a latch whose own output ends its reset) must
                // still complete to 0 or 1 instead of freezing q at an intermediate level.
                check_pins(c.name, "latch", {"setPlus", "setMinus", "resetPlus", "resetMinus",
                                             "outPlus", "outMinus"});
                const double sThr = required("setThreshold");
                const double rThr = required("resetThreshold");
                const double hi   = required("outputHigh");
                const double lo   = required("outputLow");
                const std::string dom = required_str("dominance");
                if (dom != "set" && dom != "reset")
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.dominance",
                        "CiasCircuitConverter: latch '" + c.name + "' has unknown dominance '" +
                        dom + "' (expected set/reset)");
                const std::string nd = c.name + "__d";
                const std::string nq = c.name + "__q";
                const std::string setCond = "V(" + node_of(c.name, "setPlus") + ","
                                          + node_of(c.name, "setMinus") + ")>(" + num(sThr) + ")";
                const std::string rstCond = "V(" + node_of(c.name, "resetPlus") + ","
                                          + node_of(c.name, "resetMinus") + ")>(" + num(rThr) + ")";
                const std::string hold = tern("V(" + nq + ")>0.5", "1", "0");
                const std::string stExpr = (dom == "reset")
                    ? tern(rstCond, "0", tern(setCond, "1", hold))    // reset checked FIRST
                    : tern(setCond, "1", tern(rstCond, "0", hold));
                body << "B" << c.name << "_st " << nd << " 0 V=" << stExpr << "\n";
                body << "R" << c.name << "_st " << nd << " " << nq << " 1\n";
                body << "C" << c.name << "_st " << nq << " 0 1n\n";
                body << "B" << c.name << " " << node_of(c.name, "outPlus") << " "
                     << node_of(c.name, "outMinus") << " V=(" << num(lo) << ")+((" << num(hi)
                     << ")-(" << num(lo) << "))*V(" << nq << ")\n";
            }
            else { // famKey == "timer"
                const std::string mode = required_str("mode");
                const double hi = required("outputHigh");
                const double lo = required("outputLow");
                if (mode == "astable") {
                    // Free-running rectangular output -> native PULSE between outputLow and
                    // outputHigh (eps = period/1000, the same ideal-edge constant).
                    check_pins(c.name, "timer", {"outPlus", "outMinus"});
                    const double period = required("period");
                    const double duty   = required("dutyCycle");
                    if (period <= 0.0)
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.period",
                            "CiasCircuitConverter: timer '" + c.name + "' has non-positive period");
                    if (duty <= 0.0 || duty >= 1.0)
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.dutyCycle",
                            "CiasCircuitConverter: timer '" + c.name +
                            "' dutyCycle must lie in (0, 1)");
                    const double eps = period * 1e-3;
                    body << "V" << c.name << " " << node_of(c.name, "outPlus") << " "
                         << node_of(c.name, "outMinus") << " PULSE(" << num(lo) << " " << num(hi)
                         << " 0 " << num(eps) << " " << num(eps) << " " << num(duty * period)
                         << " " << num(period) << ")\n";
                } else if (mode == "monostable") {
                    // Canonical one-shot template: (1) trigger level B-source, polarity-
                    // normalised to "active = 1"; (2) edge detector = 10 ns RC delay of the
                    // level, edge = V(lvl)-V(lvld)>0.5 (~7 ns wide, long enough to settle the
                    // 1 ns state RC); (3) pulse state q, self-holding like the latch; (4) time
                    // ramp = 1 nA into 1 nF (slope 1 V/s, so V(tr) is elapsed SECONDS) with a
                    // discharge switch, compared against onTime to end the pulse.
                    // retriggerable=true: an edge always (re)sets q AND discharges the ramp;
                    // retriggerable=false: edges are examined only in the idle branch and the
                    // ramp discharges only while idle — mid-pulse triggers are ignored.
                    check_pins(c.name, "timer", {"trgPlus", "trgMinus", "outPlus", "outMinus"});
                    const double thr    = required("threshold");
                    const double onTime = required("onTime");
                    const std::string polarity = required_str("polarity");
                    if (onTime <= 0.0)
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.onTime",
                            "CiasCircuitConverter: timer '" + c.name + "' has non-positive onTime");
                    if (polarity != "risingEdge" && polarity != "fallingEdge")
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.polarity",
                            "CiasCircuitConverter: timer '" + c.name + "' has unknown polarity '" +
                            polarity + "' (expected risingEdge/fallingEdge)");
                    if (!b.contains("retriggerable") || !b.at("retriggerable").is_boolean())
                        throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.retriggerable",
                            "CiasCircuitConverter: timeBase timer '" + c.name +
                            "' behavioral block is missing required 'retriggerable'");
                    const bool retrig = b.at("retriggerable").get<bool>();
                    const std::string lvl  = c.name + "__lvl";
                    const std::string lvld = c.name + "__lvld";
                    const std::string nd   = c.name + "__d";
                    const std::string nq   = c.name + "__q";
                    const std::string tr   = c.name + "__tr";
                    const std::string rst  = c.name + "__rst";
                    const std::string model = "TMR_" + c.name;
                    const std::string lvlCond = "V(" + node_of(c.name, "trgPlus") + ","
                                              + node_of(c.name, "trgMinus") + ")"
                                              + (polarity == "risingEdge" ? ">" : "<")
                                              + "(" + num(thr) + ")";
                    const std::string edge   = "V(" + lvl + ")-V(" + lvld + ")>0.5";
                    const std::string ended  = "V(" + tr + ")>=(" + num(onTime) + ")";
                    const std::string active = "V(" + nq + ")>0.5";
                    const std::string idle   = "V(" + nq + ")<0.5";
                    const std::string qExpr = retrig
                        ? tern(edge, "1", tern(active, tern(ended, "0", "1"), "0"))
                        : tern(active, tern(ended, "0", "1"), tern(edge, "1", "0"));
                    const std::string rstExpr = retrig
                        ? tern(edge, "1", tern(idle, "1", "0"))
                        : tern(idle, "1", "0");
                    body << "B" << c.name << "_lvl " << lvl << " 0 V=" << tern(lvlCond, "1", "0") << "\n";
                    body << "R" << c.name << "_ed " << lvl << " " << lvld << " 10\n";
                    body << "C" << c.name << "_ed " << lvld << " 0 1n\n";
                    body << "B" << c.name << "_st " << nd << " 0 V=" << qExpr << "\n";
                    body << "R" << c.name << "_st " << nd << " " << nq << " 1\n";
                    body << "C" << c.name << "_st " << nq << " 0 1n\n";
                    body << "B" << c.name << "_chg 0 " << tr << " I=1e-9\n";
                    body << "C" << c.name << "_tr " << tr << " 0 1n\n";
                    body << "B" << c.name << "_rst " << rst << " 0 V=" << rstExpr << "\n";
                    body << "S" << c.name << "_rst " << tr << " 0 " << rst << " 0 " << model << "\n";
                    // Vt/Vh, not Von/Voff: ngspice-42 ignores Von/Voff on SW models (comparator
                    // precedent — the same card works in both dialects).
                    body << ".model " << model << " SW(Vt=0.5 Vh=0.2 Ron=1 Roff=1e9)\n";
                    body << "B" << c.name << " " << node_of(c.name, "outPlus") << " "
                         << node_of(c.name, "outMinus") << " V=(" << num(lo) << ")+((" << num(hi)
                         << ")-(" << num(lo) << "))*V(" << nq << ")\n";
                } else {
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.mode",
                        "CiasCircuitConverter: timer '" + c.name + "' has unknown mode '" + mode +
                        "' (expected monostable/astable)");
                }
            }
        }
        else if (d.contains("behavioral")) {
            const json& beh = d.at("behavioral");
            const std::string nature = beh.at("nature").get<std::string>();

            // Substitute expression variables (used by flux/charge):
            //   i(<designator>)  -> I(V<designator>)   (sibling source current, both dialects)
            //   bare i           -> own port current   (dialect-specific realization)
            //   bare v           -> own branch voltage
            auto subst_own_vars = [&](std::string expr,
                                      const std::string& own_current,
                                      const std::string& own_voltage) -> std::string {
                expr = subst_sibling_currents(expr);
                expr = std::regex_replace(expr, std::regex(R"(\bi\b(?!\s*\())"), own_current);
                expr = std::regex_replace(expr, std::regex(R"(\bv\b(?!\s*\())"), own_voltage);
                return expr;
            };
            if (nature == "flux" || nature == "charge") {
                check_pins(c.name, "behavioral", {"1", "2"});
                const std::string n1 = node_of(c.name, "1");
                const std::string n2 = node_of(c.name, "2");
                const std::string expr = beh.at("expression").get<std::string>();
                if (dialect == SpiceDialect::Ltspice) {
                    // Native LTspice attributes: the branch variable is 'x'
                    // (i for Flux=, v for Q=).
                    const char* ownVar = (nature == "flux") ? R"(\bi\b(?!\s*\())" : R"(\bv\b(?!\s*\())";
                    std::string lt_expr = subst_sibling_currents(expr);
                    lt_expr = std::regex_replace(lt_expr, std::regex(ownVar), "x");
                    body << (nature == "flux" ? "L" : "C") << c.name << " " << n1 << " " << n2
                         << (nature == "flux" ? " Flux=" : " Q=") << lt_expr << "\n";
                } else {
                    // ngspice: the state held on a real capacitor through a scaled aux node in Norton
                    // form (emit_implicit_state), with no series terminal sense: charge -> G drives
                    // dQ/dt, flux -> E puts dPsi/dt across the terminals. Implicit, so stiff circuits
                    // keep their timestep. (Until ABT #3481's follow-up this was B I=ddt(Q) /
                    // V=ddt(Psi): ngspice's ddt() is an explicit, lagged finite difference with no
                    // Jacobian entry.)
                    // Own current i = the current ENTERING terminal 1 (state_own_current: I(E<name>)
                    // for flux, V(qc__<name>)/R0 for charge) — the same convention as the Chan
                    // branch and LTspice's x. (A reversed sign turns an odd Psi(i) into an
                    // energy-GENERATING inductor.)
                    // Scale S = 1/(the expression's maximum slope over the record's own stated
                    // behavioral.variableRange, PEAS-RFC 0008) and reference f(0) (nature_scale). No
                    // stated range: typed refusal (VariableRangeNotStated), never an assumed range or a
                    // secant. minimum >= maximum, an expression that cannot be evaluated, or one with no
                    // slope on the range: InvalidValue.
                    if (!beh.contains("variableRange"))
                        throw CiasConversionError(CiasConversionReason::VariableRangeNotStated, "behavioral.variableRange",
                            "CiasCircuitConverter: behavioral " + nature + " '" + c.name + "' states no variableRange "
                            "(the range of its " + (nature == "flux" ? "current i" : "voltage v") +
                            "), needed to scale its ngspice realization by the expression's maximum slope");
                    const json& range = beh.at("variableRange");
                    const double lo = range.at("minimum").get<double>();
                    const double hi = range.at("maximum").get<double>();
                    if (!std::isfinite(lo) || !std::isfinite(hi) || !(lo < hi))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.variableRange",
                            "CiasCircuitConverter: behavioral " + nature + " '" + c.name + "' variableRange [" +
                            num(lo) + ", " + num(hi) + "] is not finite with minimum < maximum");
                    const auto [scale, ref] = nature_scale(expr, c.name, nature, lo, hi);
                    const std::string subst = subst_own_vars(
                        expr, state_own_current(c.name, nature == "flux", scale), "V(" + n1 + "," + n2 + ")");
                    emit_implicit_state(body, c.name, n1, n2, subst, scale, ref, nature == "flux");
                }
            }
            else if (nature == "piecewiseLinearCharge") {
                // PEAS piecewiseLinearCharge (§18.6 of the topology-search proposal, PEAS 8d11790): a
                // two-terminal capacitor whose charge Q(v), v = V(1) - V(2), is given by breakpoints and
                // is linear between them, so the capacitance is constant on each segment. Used for a
                // MOSFET's Coss lowered from SAS curves.cossVsVds.
                //   LTspice: C<name> n1 n2 Q=table(x, v1,q1, ...)
                //   ngspice: the charge is held by a real capacitor, so the integration is implicit, and no
                //   voltage-source branch carries dQ/dt (Norton form):
                //     B<name>   0 q__<name> I=(S/R0)*(pwl(V(n1,n2), v1,q1, ...)-q0)   Norton source
                //     Rb_<name> q__<name> 0 R0                    open-circuit V(q__) = S*(Q(v)-q0)
                //     Cq_<name> q__<name> qc__<name> 1/S          its current is dQ/dt (lagged, below)
                //     Rqs_<name> qc__<name> 0 R0                  V(qc__)/R0 = that current
                //     G<name>   n1 n2 qc__<name> 0 1/R0          drives it n1 -> n2
                //   S = 1/C_max (C_max = the largest segment capacitance of the table), R0 = tau*S/2 with
                //   tau = kPwlChargeTau = 1e-14 s, so (Rb + Rqs)*Cq = tau.
                //   APPROXIMATION (stated, bounded): the terminal current is dQ/dt through a first-order lag
                //   of tau (corner 16 THz): |i - dQ/dt| <= tau * max|d2Q/dt2|, and the delivered charge
                //   trails Q(v) - q0 by tau * i. Measured (RC step 400 V / 10 ohm into the C3M0021120K
                //   table vs an ODE reference): tau 1e-14..1e-12 give max 0.044..0.064 V, rms
                //   0.002..0.0045 V, no worse than the exact-current form below (max 0.0645 V, rms
                //   0.0045 V): at tau = 1e-14 s the lag is not the dominant error.
                //   Why no voltage-source branch: an MNA branch current (of a V, E, B V= or 0 V sense
                //   source) is a Newton-checked unknown, tested against abstol (1e-9 A). If a capacitor's
                //   current flows through one, it is C*dv/h; between Newton iterations a node voltage moves
                //   legitimately by up to its own tolerance, which moves that current by (C/h)*dv, growing
                //   as 1/h. Near a switching edge h gets small, Newton cannot meet 1e-9 A, the step is cut,
                //   C/h grows: a spiral to "timestep too small". Until 2026-12-09 this element was
                //   'B q__ 0 V=S*(Q-q0)', 'Cq q__ qc__ 1/S', 'Vqsense qc__ 0 DC 0', 'F n1 n2 Vqsense 1':
                //   the real cuk and cllc decks aborted with it (cllc on the Vqsense branch); controlled
                //   tests on a synthetic cuk with a plain 1 nF Coss showed the same abort whenever a C's
                //   current ran through any V-type branch (a 0 V sense in series, a B V= or a linear E
                //   driving a C, even 1e-18 F), none without one, and none with abstol raised to 1e-3 A.
                //   In the Norton form every unknown is a node voltage: q__ moves at most as fast as the
                //   port (dV(q__)/dv = C(v)/C_max <= 1) and qc__ is R0 times the current.
                //   Why S = 1/C_max: the aux voltage then never outruns the port voltage, so the voltage
                //   tolerances (vntol, reltol) weigh it like a node voltage; an aux much larger than the
                //   port (S = 1e12 on a 1 nF table) aborted.
                //   The table is the producer's breakpoints, unchanged: Q(v) is the measured curve exactly
                //   (linear between breakpoints, as the atom states); nothing is smoothed, thinned or
                //   linearised. Cq is integrated by the transient method like any capacitor, so the element
                //   conserves charge, and the Jacobian carries C(v) = dQ/dv through the pwl derivative.
                //   Why not B I=ddt(pwl(...)) (the emission until ABT #3481): ngspice's ddt() is not
                //   integrated by the transient method. PTddt (ngspice src/spicelib/parser/ptfuncs.c)
                //   returns a finite difference of its argument over PREVIOUS accepted time points, and
                //   its derivative in the parse tree is the constant 0 (inpptree.c, case PTF_DDT). The
                //   capacitor current is therefore explicit and lagged, with no Jacobian entry: Coss of
                //   ~100 nF at 0 V against a 24 mOhm switch is an unstable explicit step, and every
                //   real-MOSFET deck aborted with "timestep too small" within 30 ps..3.7 us (ABT #3481;
                //   a 400 V step through 10 ohm into one Coss aborts the same way).
                //   Why not ngspice's own 'C n1 n2 Q={...}' (its front end expands it to G + L + B, the
                //   charge held as an inductor current): '.options cshunt' (which Kirchhoff decks set)
                //   puts a capacitor on that inductor's node as well, which shunts the charge path; on a
                //   400 V step through 10 ohm the node then followed the source as if Coss were absent.
                //   Here a shunt capacitor on q__<name> is fed by the Norton source (error i_shunt*R0, a
                //   few mV at most), and one on qc__<name> sits in parallel with R0 (pole R0*cshunt, far
                //   above the lag corner): no error of note from cshunt.
                //   Reference q0 = Q(0) (the table's own interpolation) when 0 V is inside the table,
                //   otherwise q_first. The charge is defined up to a constant, so q0 does not change the
                //   current; it only makes a 'uic' start consistent: ngspice then starts Cq at the
                //   voltage of its nodes' .ic (0 V, the aux nodes have none) and unset nodes at 0 V, so
                //   Q(0) - q0 = 0. A deck whose '.ic' puts other than 0 V across the element starts with a
                //   charge step of Q(v_ic) - q0 at t = 0 (a linear C would take its .ic voltage instead).
                //   A table whose charge does not change at all (C = 0 on the whole range) has no scale
                //   and is refused (InvalidValue).
                // The atom states that a solver must refuse a solution outside [v_first, v_last]. A
                // simulator cannot refuse. ngspice pwl() extrapolates its end segments linearly (verified
                // in ngspice-45.2 src/spicelib/parser/ptfuncs.c PTpwl); what LTspice table() returns
                // outside its points is NOT verified here (no primary source found; it is commonly said
                // to hold the end value, which would make C = 0 there). Either way the result is outside
                // the model, so the emitter states the range in the deck, as a comment on the element,
                // for the result to be checked against it. Inside the range both interpolate linearly.
                // The atom's own consumer checks (a schema cannot compare array items) are done here:
                // voltages strictly ascending, charges non-decreasing (C >= 0); a violation throws.
                check_pins(c.name, "behavioral piecewiseLinearCharge", {"1", "2"});
                if (!beh.contains("points"))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.points",
                        "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' has no points");
                const json& pts = beh.at("points");
                if (!pts.is_array() || pts.size() < 2)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.points",
                        "CiasCircuitConverter: piecewiseLinearCharge '" + c.name +
                        "' points must be an array of at least two breakpoints");
                std::vector<std::pair<double, double>> vq;
                for (size_t k = 0; k < pts.size(); ++k) {
                    const std::string at = "behavioral.points[" + std::to_string(k) + "]";
                    const json& p = pts[k];
                    if (!p.is_object() || !p.contains("voltage") || !p.contains("charge")
                        || !p.at("voltage").is_number() || !p.at("charge").is_number())
                        throw CiasConversionError(CiasConversionReason::InvalidValue, at,
                            "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' breakpoint " +
                            std::to_string(k) + " is not a {voltage, charge} pair of numbers");
                    const double v = p.at("voltage").get<double>(), q = p.at("charge").get<double>();
                    if (!std::isfinite(v) || !std::isfinite(q))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, at,
                            "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' breakpoint " +
                            std::to_string(k) + " is not finite");
                    if (k > 0 && !(v > vq.back().first))
                        throw CiasConversionError(CiasConversionReason::BreakpointsNotMonotonic, at + ".voltage",
                            "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' voltages are not "
                            "strictly ascending at breakpoint " + std::to_string(k) + " (" + num(vq.back().first) +
                            " then " + num(v) + " V)");
                    if (k > 0 && q < vq.back().second)
                        throw CiasConversionError(CiasConversionReason::BreakpointsNotMonotonic, at + ".charge",
                            "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' charge decreases at "
                            "breakpoint " + std::to_string(k) + " (" + num(vq.back().second) + " then " +
                            num(q) + " C): a negative capacitance");
                    vq.emplace_back(v, q);
                }
                const std::string n1 = node_of(c.name, "1");
                const std::string n2 = node_of(c.name, "2");
                std::string table;
                for (const auto& [v, q] : vq) table += ", " + num(v) + "," + num(q);
                body << "* piecewiseLinearCharge " << c.name << ": Q(v) is defined only for V(" << n1 << ","
                     << n2 << ") in [" << num(vq.front().first) << ", " << num(vq.back().first) << "] V; "
                     << (dialect == SpiceDialect::Ltspice
                             ? "outside it LTspice table() returns a value the model does not define"
                             : "outside it ngspice pwl() extrapolates the end segment")
                     << ", which is outside the model: check the result stays inside the range\n";
                if (dialect == SpiceDialect::Ltspice) {
                    body << "C" << c.name << " " << n1 << " " << n2 << " Q=table(x" << table << ")\n";
                } else {
                    const double qSpan = vq.back().second - vq.front().second;
                    if (!(qSpan > 0.0))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.points",
                            "CiasCircuitConverter: piecewiseLinearCharge '" + c.name + "' charge is " +
                            num(vq.front().second) + " C at every breakpoint: no capacitance on the whole range");
                    double cMax = 0.0;   // the largest segment capacitance; > 0 because the charge rises somewhere
                    for (size_t k = 1; k < vq.size(); ++k)
                        cMax = std::max(cMax, (vq[k].second - vq[k - 1].second) / (vq[k].first - vq[k - 1].first));
                    double q0 = vq.front().second;
                    if (vq.front().first <= 0.0 && 0.0 <= vq.back().first) {
                        for (size_t k = 1; k < vq.size(); ++k) {
                            if (vq[k].first >= 0.0) {
                                const auto& [va, qa] = vq[k - 1];
                                const auto& [vb, qb] = vq[k];
                                q0 = qa + (qb - qa) * (0.0 - va) / (vb - va);
                                break;
                            }
                        }
                    }
                    emit_norton_charge(body, c.name, n1, n2, "pwl(V(" + n1 + "," + n2 + ")" + table + ")", cMax, q0);
                }
            }
            else if (nature == "piecewiseLinearCapacitance") {
                // PEAS piecewiseLinearCapacitance (continuous Coss; Alf's decisions of 2026-12-08 evening and
                // 2026-12-10): a two-terminal capacitor whose C(v), v = V(1) - V(2), is given at breakpoints
                // (v_k, C_k) and is linear between them, so C passes through every breakpoint and Q(v) is quadratic
                // on each segment. Used for a MOSFET's Coss lowered from SAS curves.cossVsVds (the measured points).
                //   Q(v) = C_1*(v - v_1) + sum_{k=1..n} (s_k - s_{k-1})/2 * uramp(v - v_k)^2,
                //   s_k = (C_{k+1} - C_k)/(v_{k+1} - v_k) the slope of C on segment k, s_0 = 0, and s_n = 0: the
                //   sum is closed, so above v_n the slopes cancel and C holds at C_n (decision D4, 2026-12-10);
                //   below v_1 every uramp is 0 and C holds at C_1. Q(v_1) = 0, and the charge difference between
                //   two breakpoints is the trapezoid of their capacitances, as the atom states.
                //   ngspice: the Norton realisation of piecewiseLinearCharge (emit_norton_charge, every reason
                //   given in that branch) with this Q(v) written as two exact pwl() tables, v*pwl(v; C/2) +
                //   pwl(v; Q - v*C/2) (see below), in place of the pwl() charge table; S = 1/C_max, C_max = the largest
                //   breakpoint capacitance (C is linear between breakpoints, so it is the largest C anywhere in
                //   the range); q0 = Q(0) when 0 V is inside the range, otherwise Q(v_1) = 0.
                //   LTspice: C<name> n1 n2 Q=<the uramp expression above in x>. Checked against the LTspice
                //   documentation only (C with Q= takes an expression in x; uramp() is a behavioral function);
                //   never run in LTspice here.
                //   Each square is written uramp(..)*uramp(..), not ^2, so the derivative is the product rule
                //   with no power function at 0. Coefficients and breakpoints are written round-trip exact
                //   (num17: the shortest decimal that reads back as the same double, at most 17 significant
                //   digits): the sum cancels (at the last breakpoint of IPW60R024CFD7 its largest C term is
                //   ~1.6e5 times the C it leaves), so 10 digits would leave ~1e-5 relative in C.
                // Outside [v_1, v_n] the atom is undefined; the deck states the range and what the expression
                // does there (C held at the end value). The atom's consumer checks: voltages strictly ascending
                // (BreakpointsNotMonotonic), every capacitance finite and > 0 (InvalidValue).
                check_pins(c.name, "behavioral piecewiseLinearCapacitance", {"1", "2"});
                if (!beh.contains("points"))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.points",
                        "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name + "' has no points");
                const json& pts = beh.at("points");
                if (!pts.is_array() || pts.size() < 2)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.points",
                        "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name +
                        "' points must be an array of at least two breakpoints");
                std::vector<std::pair<double, double>> vc;
                for (size_t k = 0; k < pts.size(); ++k) {
                    const std::string at = "behavioral.points[" + std::to_string(k) + "]";
                    const json& p = pts[k];
                    if (!p.is_object() || !p.contains("voltage") || !p.contains("capacitance")
                        || !p.at("voltage").is_number() || !p.at("capacitance").is_number())
                        throw CiasConversionError(CiasConversionReason::InvalidValue, at,
                            "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name + "' breakpoint " +
                            std::to_string(k) + " is not a {voltage, capacitance} pair of numbers");
                    const double v = p.at("voltage").get<double>(), cap = p.at("capacitance").get<double>();
                    if (!std::isfinite(v) || !std::isfinite(cap))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, at,
                            "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name + "' breakpoint " +
                            std::to_string(k) + " is not finite");
                    if (!(cap > 0.0))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, at + ".capacitance",
                            "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name + "' capacitance " +
                            num(cap) + " F at breakpoint " + std::to_string(k) + " is not > 0");
                    if (k > 0 && !(v > vc.back().first))
                        throw CiasConversionError(CiasConversionReason::BreakpointsNotMonotonic, at + ".voltage",
                            "CiasCircuitConverter: piecewiseLinearCapacitance '" + c.name + "' voltages are not "
                            "strictly ascending at breakpoint " + std::to_string(k) + " (" + num(vc.back().first) +
                            " then " + num(v) + " V)");
                    vc.emplace_back(v, cap);
                }
                const std::string n1 = node_of(c.name, "1");
                const std::string n2 = node_of(c.name, "2");
                const std::string x = dialect == SpiceDialect::Ltspice ? std::string("x") : "V(" + n1 + "," + n2 + ")";
                // slope[k] = s_k for k = 0..n (s_0 = 0 before the first breakpoint, s_n = 0 after the last).
                const size_t n = vc.size();
                std::vector<double> slope(n + 1, 0.0);
                for (size_t k = 1; k < n; ++k)
                    slope[k] = (vc[k].second - vc[k - 1].second) / (vc[k].first - vc[k - 1].first);
                std::string q = num17(vc[0].second) + "*(" + x + "-(" + num17(vc[0].first) + "))";
                for (size_t k = 0; k < n; ++k) {
                    const double coef = (slope[k + 1] - slope[k]) / 2.0;
                    if (coef == 0.0) continue;   // C's slope does not change at this breakpoint: the term is 0
                    const std::string u = "uramp(" + x + "-(" + num17(vc[k].first) + "))";
                    q += "+(" + num17(coef) + ")*" + u + "*" + u;
                }
                body << "* piecewiseLinearCapacitance " << c.name << ": C(v) is defined only for V(" << n1 << ","
                     << n2 << ") in [" << num(vc.front().first) << ", " << num(vc.back().first) << "] V; outside it "
                     << "the expression holds C at the end value (" << num(vc.front().second) << " F below, "
                     << num(vc.back().second) << " F above), which is outside the model: check the result stays "
                        "inside the range\n";
                if (dialect == SpiceDialect::Ltspice) {
                    body << "C" << c.name << " " << n1 << " " << n2 << " Q=" << q << "\n";
                } else {
                    double cMax = 0.0;
                    for (const auto& [v, cap] : vc) cMax = std::max(cMax, cap);   // > 0: every C is > 0
                    // q0 = Q(0) from the segment's own quadratic (the same Q as the expression, without its
                    // cancellation), when 0 V is inside the range; else Q(v_1) = 0.
                    double q0 = 0.0;
                    if (vc.front().first <= 0.0 && 0.0 <= vc.back().first) {
                        double qk = 0.0;   // Q at the left breakpoint of segment k
                        for (size_t k = 1; k < n; ++k) {
                            const auto& [va, ca] = vc[k - 1];
                            const auto& [vb, cb] = vc[k];
                            if (vb >= 0.0) {
                                const double t = 0.0 - va;
                                q0 = qk + ca * t + slope[k] * t * t / 2.0;
                                break;
                            }
                            qk += (ca + cb) / 2.0 * (vb - va);
                        }
                    }
                    // The same Q(v) as two exact pwl() tables instead of the uramp sum (ngspice evaluates every
                    // term of the sum, and of its derivative, at every load; pwl() is a binary search):
                    //   Q(v) = v*C(v)/2 + R(v).  On a segment C is linear with slope s, so (v*C/2)'' = s = Q'':
                    //   R = Q - v*C/2 is linear on every segment and continuous, hence a pwl() table itself.
                    // One extra point beyond each end (C held) makes both tables extrapolate with C constant (D4).
                    const double span = vc.back().first - vc.front().first;
                    std::string half, rest;
                    auto add = [&](double v, double cap, double qv) {
                        half += ", " + num17(v) + "," + num17(cap / 2.0);
                        rest += ", " + num17(v) + "," + num17(qv - v * cap / 2.0);
                    };
                    double qk = 0.0;
                    add(vc.front().first - span, vc.front().second, -vc.front().second * span);
                    for (size_t k = 0; k < n; ++k) {
                        if (k > 0)
                            qk += (vc[k].second + vc[k - 1].second) / 2.0 * (vc[k].first - vc[k - 1].first);
                        add(vc[k].first, vc[k].second, qk);
                    }
                    add(vc.back().first + span, vc.back().second, qk + vc.back().second * span);
                    emit_norton_charge(body, c.name, n1, n2,
                                       "(" + x + "*pwl(" + x + half + ")+pwl(" + x + rest + "))", cMax, q0);
                }
            }
            else if (nature == "piecewiseLinearDiode") {
                // PEAS piecewiseLinearDiode (S10, §18.12 of the topology-search proposal): the (Vf, Rd)
                // diode. v = V(anode) - V(cathode), i(v) = G*v + max(v - Vf, 0)/Rd, G = 0 for offState
                // 'open', G = offState.conductance for 'parallelConductance'. One text for both dialects:
                //   B<name> <anode> <cathode> I=[G*V(a,k)+]max(V(a,k)-Vf,0)/Rd
                // A B-source I= drives current from its first node through itself to its second, so the
                // current enters the anode (the atom's convention) and no sense source is needed. ngspice
                // differentiates max() through its ternary rewrite; LTspice has max() natively. The
                // characteristic is exact (no smoothing). 'open' is written exactly: no conductance is
                // added here; a deck that needs a DC path gets it from the producer stating
                // 'parallelConductance'.
                // Consumer checks (finite numbers, the schema's ranges, a known offState kind) throw typed.
                check_pins(c.name, "behavioral piecewiseLinearDiode", {"anode", "cathode"});
                auto number_field = [&](const char* key) -> double {
                    const std::string field = std::string("behavioral.") + key;
                    if (!beh.contains(key))
                        throw CiasConversionError(CiasConversionReason::MissingField, field,
                            "CiasCircuitConverter: piecewiseLinearDiode '" + c.name + "' has no " + key);
                    const json& x = beh.at(key);
                    if (!x.is_number() || !std::isfinite(x.get<double>()))
                        throw CiasConversionError(CiasConversionReason::InvalidValue, field,
                            "CiasCircuitConverter: piecewiseLinearDiode '" + c.name + "' " + key +
                            " is not a finite number");
                    return x.get<double>();
                };
                const double vf = number_field("thresholdVoltage");
                if (vf < 0)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.thresholdVoltage",
                        "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                        "' thresholdVoltage must be >= 0 V, got " + num(vf));
                const double rd = number_field("slopeResistance");
                if (!(rd > 0))
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.slopeResistance",
                        "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                        "' slopeResistance must be > 0 Ohm, got " + num(rd));
                if (!beh.contains("offState"))
                    throw CiasConversionError(CiasConversionReason::MissingField, "behavioral.offState",
                        "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                        "' has no offState (open or parallelConductance; there is no default)");
                const json& off = beh.at("offState");
                if (!off.is_object() || !off.contains("kind") || !off.at("kind").is_string())
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.offState.kind",
                        "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                        "' offState must be an object with a string 'kind'");
                const std::string kind = off.at("kind").get<std::string>();
                std::optional<double> g;   // engaged only for 'parallelConductance'
                if (kind == "parallelConductance") {
                    if (!off.contains("conductance"))
                        throw CiasConversionError(CiasConversionReason::MissingField,
                            "behavioral.offState.conductance",
                            "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                            "' offState parallelConductance has no conductance");
                    const json& gx = off.at("conductance");
                    if (!gx.is_number() || !std::isfinite(gx.get<double>()) || !(gx.get<double>() > 0))
                        throw CiasConversionError(CiasConversionReason::InvalidValue,
                            "behavioral.offState.conductance",
                            "CiasCircuitConverter: piecewiseLinearDiode '" + c.name +
                            "' offState conductance must be a finite number > 0 S");
                    g = gx.get<double>();
                } else if (kind != "open") {
                    throw CiasConversionError(CiasConversionReason::UnknownDiscriminator, "behavioral.offState.kind",
                        "CiasCircuitConverter: piecewiseLinearDiode '" + c.name + "' has unknown offState kind '" +
                        kind + "' (expected open/parallelConductance)");
                }
                const std::string na = node_of(c.name, "anode");
                const std::string nk = node_of(c.name, "cathode");
                const std::string vak = "V(" + na + "," + nk + ")";
                const std::string cond = "max(" + vak + "-" + num(vf) + ",0)/" + num(rd);
                body << "* piecewiseLinearDiode " << c.name << ": i = " << cond
                     << (g ? " + " + num(*g) + "*" + vak : std::string())
                     << "; off state " << (g ? "parallelConductance G=" + num(*g) + " S" : std::string("open"))
                     << "; exact (no smoothing), no breakdown, no junction capacitance, no reverse recovery\n";
                body << "B" << c.name << " " << na << " " << nk << " I="
                     << (g ? num(*g) + "*" + vak + "+" : std::string()) << cond << "\n";
            }
            else if (nature == "source") {
                // Fixed internal source (macromodel part). A 0 V source is an ideal ammeter:
                // sibling expressions reference its current as i(<this designator>).
                const std::string quantity = beh.at("quantity").get<std::string>();
                const json& across = beh.at("across");
                const std::string a0 = across[0].get<std::string>();
                const std::string a1 = across[1].get<std::string>();
                check_pins(c.name, "behavioral source", {a0, a1});
                const double value = resolved_leaf(beh.at("value"), "value of source " + c.name);
                if (quantity == "voltage")
                    body << "V" << c.name << " " << node_of(c.name, a0) << " "
                         << node_of(c.name, a1) << " " << num(value) << "\n";
                else if (quantity == "current")
                    body << "I" << c.name << " " << node_of(c.name, a0) << " "
                         << node_of(c.name, a1) << " " << num(value) << "\n";
                else
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.quantity",
                        "CiasCircuitConverter: source '" + c.name + "' has unknown quantity '" +
                        quantity + "' (expected voltage/current)");
            }
            else if (nature == "switch") {
                // Voltage-controlled hysteretic switch (SPICE S / .model SW).
                const json& across = beh.at("across");
                const json& control = beh.at("control");
                const std::string a0 = across[0].get<std::string>(), a1 = across[1].get<std::string>();
                const std::string c0 = control[0].get<std::string>(), c1 = control[1].get<std::string>();
                check_pins(c.name, "behavioral switch", {a0, a1, c0, c1});
                const double ron  = beh.at("ron").get<double>();
                const double roff = beh.at("roff").get<double>();
                const double vOn  = beh.at("vOn").get<double>();
                const double vOff = beh.at("vOff").get<double>();
                if (vOn <= vOff)
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.vOn",
                        "CiasCircuitConverter: switch '" + c.name + "' has vOn <= vOff — "
                        "zero/negative hysteresis switches are not supported (LTspice treats "
                        "negative Vh as a smooth transition, changing the semantics)");
                const std::string model = "SWM_" + c.name;
                body << "S" << c.name << " " << node_of(c.name, a0) << " " << node_of(c.name, a1)
                     << " " << node_of(c.name, c0) << " " << node_of(c.name, c1) << " " << model << "\n";
                if (dialect == SpiceDialect::Ltspice)
                    body << ".model " << model << " SW(Ron=" << num(ron) << " Roff=" << num(roff)
                         << " Vt=" << num((vOn + vOff) / 2.0) << " Vh=" << num((vOn - vOff) / 2.0)
                         << ")\n";
                else
                    body << ".model " << model << " SW(Ron=" << num(ron) << " Roff=" << num(roff)
                         << " Von=" << num(vOn) << " Voff=" << num(vOff) << ")\n";
            }
            else if (nature == "controlled") {
                // Controlled/dependent source: value = f(own terminals, sibling currents).
                // Emit between the 'across' pins; substitute i(p,q)->I(Vsense) (synthesising a
                // 0 V sense per distinct i()), v(p,q)->V(node,node), i(NAME)->I(VNAME);
                // pwl()->table() for LTspice.
                const json& out = beh.at("output");
                const std::string quantity = out.at("quantity").get<std::string>();
                if (quantity != "current" && quantity != "voltage")
                    throw CiasConversionError(CiasConversionReason::InvalidValue, "behavioral.output.quantity",
                        "CiasCircuitConverter: controlled source '" + c.name +
                        "' has unknown output quantity '" + quantity + "'");
                const json& across = out.at("across");
                const std::string na = node_of(c.name, across[0].get<std::string>());
                const std::string nb = node_of(c.name, across[1].get<std::string>());
                std::string expr = out.at("expression").get<std::string>();

                // Linear VCCS/VCVS '(K)*v(p,q)' -> NATIVE G/E element (exact). A behavioral
                // B-source is mathematically equivalent but carries a small per-element error
                // that compounds catastrophically in tightly-coupled networks (e.g. a CM choke
                // with 1000+ gyrator sources). Native E/G has no such error.
                {
                    std::smatch lm;
                    if (std::regex_match(expr, lm,
                            std::regex(R"(^\(\s*([-+0-9.eE]+)\s*\)\s*\*\s*v\(\s*(\w+)\s*,\s*(\w+)\s*\)$)",
                                       std::regex::icase))) {
                        const std::string kgain = lm[1].str();
                        const std::string cp = node_of(c.name, lm[2].str());
                        const std::string cn = node_of(c.name, lm[3].str());
                        body << (quantity == "current" ? "G" : "E") << c.name << " "
                             << na << " " << nb << " " << cp << " " << cn << " " << kgain << "\n";
                        continue;
                    }
                }

                auto subst_two_arg = [&](const std::string& fn, bool isCurrent,
                                         std::ostringstream& senses, int& k) {
                    std::regex re("\\b" + fn + "\\s*\\(\\s*(\\w+)\\s*,\\s*(\\w+)\\s*\\)",
                                  std::regex_constants::icase);
                    std::string res;
                    auto last = expr.cbegin();
                    for (auto it = std::sregex_iterator(expr.begin(), expr.end(), re);
                         it != std::sregex_iterator(); ++it) {
                        const std::smatch& m = *it;
                        res.append(last, expr.cbegin() + m.position());
                        const std::string p = node_of(c.name, m[1].str());
                        const std::string q = node_of(c.name, m[2].str());
                        if (isCurrent) {
                            const std::string sense = "Vsns_" + c.name + "_" + std::to_string(k++);
                            senses << sense << " " << p << " " << q << " DC 0\n";
                            res += "I(" + sense + ")";
                        } else {
                            res += "V(" + p + "," + q + ")";
                        }
                        last = expr.cbegin() + m.position() + m.length();
                    }
                    res.append(last, expr.cend());
                    expr = res;
                };
                std::ostringstream senses;
                int k = 0;
                subst_two_arg("i", true, senses, k);   // i(p,q) -> I(Vsense)
                subst_two_arg("v", false, senses, k);  // v(p,q) -> V(node,node)
                expr = subst_sibling_currents(expr);   // i(NAME) -> I(VNAME)
                if (dialect == SpiceDialect::Ltspice)
                    expr = std::regex_replace(expr, std::regex(R"(\bpwl\s*\()", std::regex_constants::icase),
                                              "table(");
                body << senses.str();
                body << "B" << c.name << " " << na << " " << nb << " "
                     << (quantity == "current" ? "I=" : "V=") << expr << "\n";
            }
            else if (nature == "chan") {
                check_pins(c.name, "behavioral chan", {"primary_start", "primary_end"});
                // Chan saturable core (LTspice Hc/Bs/Br material + A/Lm/Lg/N geometry).
                const json& p = beh.at("parameters");
                const std::string ps  = node_of(c.name, "primary_start");
                const std::string pe  = node_of(c.name, "primary_end");
                if (dialect == SpiceDialect::Ltspice) {
                    // B-H params (Hc/Bs/Br) may be temperature curves -> rebuild tbl(temp,...).
                    auto bhval = [&](const char* key) -> std::string {
                        const json& v = p.at(key);
                        if (v.is_number()) return num(v.get<double>());
                        // Temperature curve -> tbl(temp,...). LTspice requires an expression
                        // attribute to be braced ({...}); a bare tbl() on Hc=/Bs=/Br= is read
                        // as 0 ("missing coercive force").
                        std::ostringstream t;
                        t << "{tbl(temp";
                        for (const auto& pt : v.at("perTemperature"))
                            t << "," << num(pt.at("temperature").get<double>())
                              << "," << num(pt.at("value").get<double>());
                        t << ")}";
                        return t.str();
                    };
                    body << "L" << c.name << " " << ps << " " << pe
                         << " Hc=" << bhval("coercive_force")
                         << " Bs=" << bhval("saturation_flux_density")
                         << " Br=" << bhval("remanence_flux_density")
                         << " A="  << num(p.at("effective_area").get<double>())
                         << " Lm=" << num(p.at("magnetic_path_length").get<double>())
                         << " Lg=" << num(p.at("air_gap").get<double>())
                         << " N="  << num(p.at("turns").get<double>()) << "\n";
                } else {
                    // ngspice has no native Chan core. Emit the Rank-2 flux-based behavioral
                    // model: a B-source computes the Chan flux linkage Psi(i) from the closed-
                    // form B-H major loop, and a 1 F integrator differentiates it (V = dPsi/dt).
                    // This reproduces the SATURATION curve exactly (anhysteretic; the hysteresis
                    // loss loop is NOT modelled — that needs a Verilog-A/OSDI module). B-H params
                    // that are temperature curves are resolved at their referenceTemperature,
                    // which must be present and inside the curve's range (no silent defaults).
                    auto bh = [&](const char* key) -> double {
                        const json& v = p.at(key);
                        if (v.is_number()) return v.get<double>();
                        if (!v.contains("referenceTemperature"))
                            throw CiasConversionError(CiasConversionReason::MissingField, std::string("parameters.") + key + ".referenceTemperature",
                                "CiasCircuitConverter: chan '" + c.name + "' parameter '" + key +
                                "' is a temperature curve but has no referenceTemperature to "
                                "resolve it at");
                        const double Tref = v.at("referenceTemperature").get<double>();
                        const json& pts = v.at("perTemperature");
                        const double tFirst = pts.front().at("temperature").get<double>();
                        const double tLast  = pts.back().at("temperature").get<double>();
                        if (Tref < tFirst || Tref > tLast)
                            throw CiasConversionError(CiasConversionReason::InvalidValue, std::string("parameters.") + key + ".referenceTemperature",
                                "CiasCircuitConverter: chan '" + c.name + "' parameter '" + key +
                                "' referenceTemperature " + num(Tref) + " lies outside the curve "
                                "range [" + num(tFirst) + ", " + num(tLast) + "]");
                        double t0 = tFirst;
                        double v0 = pts.front().at("value").get<double>();
                        for (size_t i = 1; i < pts.size(); ++i) {
                            const double t1 = pts[i].at("temperature").get<double>();
                            const double v1 = pts[i].at("value").get<double>();
                            if (Tref <= t1) return v0 + (Tref - t0) / (t1 - t0) * (v1 - v0);
                            t0 = t1; v0 = v1;
                        }
                        return v0;  // Tref == tLast
                    };
                    const double Hc = bh("coercive_force");
                    const double Bs = bh("saturation_flux_density");
                    const double Br = bh("remanence_flux_density");
                    const double A  = p.at("effective_area").get<double>();
                    const double Lm = p.at("magnetic_path_length").get<double>();
                    const double N  = p.at("turns").get<double>();
                    const std::string sense = "Vsns_" + c.name;
                    const std::string ni    = ps + "__i" + c.name;
                    const std::string npsi  = c.name + "__psi";
                    const std::string ndpsi = c.name + "__dpsi";
                    const std::string vc    = "Vint_" + c.name;
                    // H = N*i/Lm ; Chan rational major-loop branches; Psi = N*A*0.5*(Bdn+Bup).
                    const std::string H   = "(" + num(N) + "*i(" + sense + ")/" + num(Lm) + ")";
                    const std::string den = num(Hc) + "*(" + num(Bs) + "/" + num(Br) + "-1)";
                    const std::string Bdn = num(Bs) + "*((" + H + ")-" + num(Hc) + ")/(abs((" + H
                                          + ")-" + num(Hc) + ")+" + den + ")";
                    const std::string Bup = num(Bs) + "*((" + H + ")+" + num(Hc) + ")/(abs((" + H
                                          + ")+" + num(Hc) + ")+" + den + ")";
                    body << sense << " " << ps << " " << ni << " DC 0\n";
                    body << "B" << c.name << "_psi " << npsi << " 0 V=" << num(N) << "*" << num(A)
                         << "*0.5*((" << Bdn << ")+(" << Bup << "))\n";
                    body << "C" << c.name << "_int " << npsi << " " << ndpsi << " 1\n";
                    body << vc << " " << ndpsi << " 0 DC 0\n";
                    body << "H" << c.name << " " << ni << " " << pe << " " << vc << " 1\n";
                }
            }
            else if (nature == "coupledInductors") {
                // N coupled windings defined by a full N x N inductance matrix [H]. Winding i
                // (1-based, matrix row order) exposes pins winding<i>_start / winding<i>_end.
                // Emission: one inductor per winding (L<name>_<i>, value L_ii) + pairwise
                // K<name>_<i>_<j> cards with k_ij = M_ij/sqrt(L_ii*L_jj) for every i<j with
                // M_ij != 0; an optional per-winding seriesResistance lowers to a series R
                // through an internal node. Validation is strict (no clamping): the matrix
                // must be square, symmetric within 1e-9 relative, diagonal > 0, |k_ij| <= 1.
                const json& lm = beh.at("inductanceMatrix");
                if (!lm.is_array() || lm.empty())
                    throw std::invalid_argument(
                        "CiasCircuitConverter: coupledInductors '" + c.name +
                        "' inductanceMatrix must be a non-empty array of rows");
                const size_t n = lm.size();
                std::vector<std::vector<double>> M(n);
                for (size_t i = 0; i < n; ++i) {
                    if (!lm[i].is_array() || lm[i].size() != n)
                        throw std::invalid_argument(
                            "CiasCircuitConverter: coupledInductors '" + c.name +
                            "' inductanceMatrix is not square: row " + std::to_string(i + 1) +
                            " has " + std::to_string(lm[i].is_array() ? lm[i].size() : 0) +
                            " entries (expected " + std::to_string(n) + ")");
                    for (size_t j = 0; j < n; ++j) {
                        if (!lm[i][j].is_number())
                            throw std::invalid_argument(
                                "CiasCircuitConverter: coupledInductors '" + c.name +
                                "' inductanceMatrix[" + std::to_string(i + 1) + "][" +
                                std::to_string(j + 1) + "] is not a number");
                        M[i].push_back(lm[i][j].get<double>());
                    }
                }
                for (size_t i = 0; i < n; ++i)
                    if (M[i][i] <= 0.0)
                        throw std::invalid_argument(
                            "CiasCircuitConverter: coupledInductors '" + c.name +
                            "' has non-positive self inductance L_" + std::to_string(i + 1) +
                            "_" + std::to_string(i + 1) + " = " + num(M[i][i]) + " H");
                for (size_t i = 0; i < n; ++i)
                    for (size_t j = i + 1; j < n; ++j) {
                        const double scale = std::max(std::abs(M[i][j]), std::abs(M[j][i]));
                        if (scale > 0.0 && std::abs(M[i][j] - M[j][i]) > 1e-9 * scale)
                            throw std::invalid_argument(
                                "CiasCircuitConverter: coupledInductors '" + c.name +
                                "' inductanceMatrix is asymmetric: M_" + std::to_string(i + 1) +
                                "_" + std::to_string(j + 1) + " = " + num(M[i][j]) + " but M_" +
                                std::to_string(j + 1) + "_" + std::to_string(i + 1) + " = " +
                                num(M[j][i]) + " (relative difference exceeds 1e-9)");
                        const double kij = M[i][j] / std::sqrt(M[i][i] * M[j][j]);
                        if (std::abs(kij) > 1.0)
                            throw std::invalid_argument(
                                "CiasCircuitConverter: coupledInductors '" + c.name +
                                "' has unphysical coupling |k_" + std::to_string(i + 1) + "_" +
                                std::to_string(j + 1) + "| = " + num(std::abs(kij)) +
                                " > 1 (M_ij exceeds sqrt(L_ii*L_jj)) — corrupt data, refusing "
                                "to clamp");
                    }
                std::vector<double> rs;
                if (beh.contains("seriesResistance")) {
                    const json& sr = beh.at("seriesResistance");
                    if (!sr.is_array() || sr.size() != n)
                        throw std::invalid_argument(
                            "CiasCircuitConverter: coupledInductors '" + c.name +
                            "' seriesResistance has " +
                            std::to_string(sr.is_array() ? sr.size() : 0) +
                            " entries but the inductanceMatrix defines " + std::to_string(n) +
                            " windings");
                    for (size_t i = 0; i < n; ++i) {
                        if (!sr[i].is_number())
                            throw std::invalid_argument(
                                "CiasCircuitConverter: coupledInductors '" + c.name +
                                "' seriesResistance[" + std::to_string(i + 1) +
                                "] is not a number");
                        const double r = sr[i].get<double>();
                        if (r < 0.0)
                            throw std::invalid_argument(
                                "CiasCircuitConverter: coupledInductors '" + c.name +
                                "' has negative seriesResistance[" + std::to_string(i + 1) +
                                "] = " + num(r) + " Ohm");
                        rs.push_back(r);
                    }
                }
                {
                    std::set<std::string> allowed;
                    for (size_t i = 1; i <= n; ++i) {
                        allowed.insert("winding" + std::to_string(i) + "_start");
                        allowed.insert("winding" + std::to_string(i) + "_end");
                    }
                    check_pins(c.name, "behavioral coupledInductors", allowed);
                }
                std::vector<std::string> indNames;
                for (size_t i = 0; i < n; ++i) {
                    const std::string idx = std::to_string(i + 1);
                    const std::string nStart = node_of(c.name, "winding" + idx + "_start");
                    const std::string nEnd   = node_of(c.name, "winding" + idx + "_end");
                    std::string lTop = nStart;
                    if (!rs.empty()) {
                        // Series winding resistance through an internal node. A 0 Ohm entry
                        // maps to the same negligible-value realization as the 0-ohm resistor
                        // atom (LTspice rejects R=0), not a data default.
                        const std::string nInt = c.name + "__w" + idx;
                        double r = rs[i];
                        if (r == 0.0) r = kZeroOhmRealization;
                        body << "R" << c.name << "_" << idx << " " << nStart << " " << nInt
                             << " " << num(r) << "\n";
                        lTop = nInt;
                    }
                    const std::string lname = "L" + c.name + "_" + idx;
                    body << lname << " " << lTop << " " << nEnd << " " << num(M[i][i]) << "\n";
                    indNames.push_back(lname);
                }
                for (size_t i = 0; i < n; ++i)
                    for (size_t j = i + 1; j < n; ++j) {
                        if (M[i][j] == 0.0) continue;
                        const double kij = M[i][j] / std::sqrt(M[i][i] * M[j][j]);
                        // ngspice cannot solve |k| == 1 (singular mutual matrix): cap the
                        // EMITTED value just below unity — the same documented simulator
                        // workaround as the magnetic branch, never applied to the data.
                        const double kEmit = (dialect == SpiceDialect::Ltspice)
                            ? kij
                            : std::max(-0.999999, std::min(kij, 0.999999));
                        body << "K" << c.name << "_" << (i + 1) << "_" << (j + 1) << " "
                             << indNames[i] << " " << indNames[j] << " " << num(kEmit) << "\n";
                    }
            }
            else if (nature == "frequencyResponse") {
                // Tabulated transfer function H(f): SPICE E (voltage) / G (current) FREQ list.
                // Stored magnitude is linear, phase is radians -> emit MAG (linear) with phase
                // converted to degrees (LTspice/ngspice FREQ table convention).
                const std::string quantity = beh.at("quantity").get<std::string>();
                const json& across  = beh.at("across");
                const json& control = beh.at("control");
                const std::string op = node_of(c.name, across[0].get<std::string>());
                const std::string on = node_of(c.name, across[1].get<std::string>());
                const std::string cp = node_of(c.name, control[0].get<std::string>());
                const std::string cn = node_of(c.name, control[1].get<std::string>());
                body << (quantity == "current" ? "G" : "E") << c.name << " " << op << " " << on
                     << " FREQ {V(" << cp << "," << cn << ")}= MAG";
                const double RAD2DEG = 57.29577951308232;  // 180/pi
                for (const auto& pt : beh.at("points"))
                    body << " (" << num(pt.at("frequency").get<double>())
                         << "," << num(pt.at("magnitude").get<double>())
                         << "," << num(pt.at("phase").get<double>() * RAD2DEG) << ")";
                body << "\n";
            }
            else {
                throw CiasConversionError(CiasConversionReason::UnknownNature, "behavioral.nature",
                    "CiasCircuitConverter: behavioral component '" + c.name +
                    "' has unknown nature '" + nature +
                    "' — expected flux/charge/piecewiseLinearCharge/piecewiseLinearCapacitance/piecewiseLinearDiode/chan/controlled/source/switch/frequencyResponse/"
                    "coupledInductors");
            }
        }
        else if (d.contains("transmissionLine")) {
            // Distributed 2-port line: SPICE O + .model LTRA(len R L C [G]).
            const json& tl  = d.at("transmissionLine");
            const json& pul = tl.at("perUnitLength");
            const std::string ip = node_of(c.name, "in_p");
            const std::string in = node_of(c.name, "in_n");
            const std::string op = node_of(c.name, "out_p");
            const std::string on = node_of(c.name, "out_n");
            const std::string model = "LTRA_" + c.name;
            body << "O" << c.name << " " << ip << " " << in << " " << op << " " << on
                 << " " << model << "\n";
            body << ".model " << model << " LTRA(len=" << num(tl.at("length").get<double>())
                 << " R=" << num(pul.at("resistance").get<double>())
                 << " L=" << num(pul.at("inductance").get<double>())
                 << " C=" << num(pul.at("capacitance").get<double>());
            if (pul.contains("conductance"))
                body << " G=" << num(pul.at("conductance").get<double>());
            body << ")\n";
        }
        else {
            throw CiasConversionError(CiasConversionReason::UnknownDiscriminator, "data",
                "CiasCircuitConverter: component '" + c.name +
                "' has an unknown PEAS discriminator — expected resistor/capacitor/magnetic/"
                "semiconductor/analog/timeBase/behavioral/transmissionLine");
        }
    }
    return body.str();
}

// ─────────────────────────────────────────────────────────────────────────────
// Public API
// ─────────────────────────────────────────────────────────────────────────────

std::string CiasCircuitConverter::to_cards(const CiasCircuit& circuit) const {
    if (target_ == CircuitSimulator::Ngspice || target_ == CircuitSimulator::Ltspice)
        return emit_peas_cards(circuit, spice_dialect());
    throw CiasConversionError(CiasConversionReason::UnsupportedSimulator, "target",
        "CiasCircuitConverter::to_cards not available for " + simulator_name(target_) +
        " (PEAS-atom card emission only supports Ngspice and Ltspice)");
}

std::string CiasCircuitConverter::to_subckt(const CiasCircuit& circuit) const {
    if (target_ == CircuitSimulator::Ngspice || target_ == CircuitSimulator::Ltspice) {
        std::ostringstream out;
        out << ".subckt " << circuit.name;
        for (const auto& p : circuit.ports) out << " " << p.name;
        out << "\n";
        out << emit_peas_cards(circuit, spice_dialect());
        out << ".ends " << circuit.name << "\n";
        return out.str();
    }

    throw CiasConversionError(CiasConversionReason::UnsupportedSimulator, "target",
        "CiasCircuitConverter: simulator '" + simulator_name(target_) +
        "' is not yet implemented");
}

std::string CiasCircuitConverter::to_subckt_json(const json& ciasJson) const {
    return to_subckt(CiasCircuit::from_json(ciasJson));
}

// ─────────────────────────────────────────────────────────────────────────────
// Structural validator (graph-level invariants the JSON Schema cannot express)
// ─────────────────────────────────────────────────────────────────────────────

std::vector<std::string> validate_cias_structure(const CiasCircuit& circuit) {
    std::vector<std::string> problems;
    if (circuit.name.empty()) problems.push_back("circuit has an empty name");

    std::set<std::string> portNames, compNames, connNames;
    for (const auto& p : circuit.ports) {
        if (p.name.empty()) problems.push_back("a port has an empty name");
        else if (!portNames.insert(p.name).second)
            problems.push_back("duplicate port name '" + p.name + "'");
    }

    // The discriminators are peas.json's top-level oneOf, generated at configure time into
    // PeasDiscriminators.hpp, so this list cannot drift from PEAS again (it did: 'thermistor'
    // until ABT #540, then potentiometer/connectorAccessory/relay/switch/protection/
    // thermalManagement/filter/rf, ABT #2576). It decides whether a component is structurally
    // well-formed, not whether the emitter can lower it: varistor/controller/connector/
    // transmissionLine and others are legal PEAS and legal here, and throw later at emission
    // (ABT #510). TAS's changed_records_gate runs this over every brick, so a gap here is a gate
    // reporting a defect that does not exist. tests/test_cias_convert.cpp cross-checks it.
    for (const auto& c : circuit.components) {
        if (c.name.empty()) problems.push_back("a component has an empty name");
        else if (!compNames.insert(c.name).second)
            problems.push_back("duplicate component name '" + c.name + "'");
        if (c.data.is_string()) continue;  // URI reference into a part-data file
        if (!c.data.is_object()) {
            problems.push_back("component '" + c.name + "' data is neither object nor URI");
            continue;
        }
        int disc = 0;
        for (const char* k : PEAS_DISCRIMINATORS) if (c.data.contains(k)) ++disc;
        if (disc != 1)
            problems.push_back("component '" + c.name + "' has " + std::to_string(disc) +
                               " discriminators (expected exactly 1)");
        if (!c.data.contains("inputs"))
            problems.push_back("component '" + c.name + "' has no inputs");
    }

    for (const auto& conn : circuit.connections) {
        if (conn.name.empty()) problems.push_back("a connection has an empty name");
        else if (!connNames.insert(conn.name).second)
            problems.push_back("duplicate connection name '" + conn.name + "'");
        if (conn.endpoints.size() < 2)
            problems.push_back("connection '" + conn.name + "' has fewer than 2 endpoints");
        int portEndpoints = 0;
        for (const auto& ep : conn.endpoints) {
            if (ep.isPinEndpoint()) {
                if (!compNames.count(ep.component))
                    problems.push_back("connection '" + conn.name +
                                       "' references unknown component '" + ep.component + "'");
            } else if (ep.isPortEndpoint()) {
                ++portEndpoints;
                if (!portNames.count(ep.port))
                    problems.push_back("connection '" + conn.name +
                                       "' references unknown port '" + ep.port + "'");
            } else {
                problems.push_back("connection '" + conn.name + "' has a malformed endpoint");
            }
        }
        if (portEndpoints > 1)
            problems.push_back("connection '" + conn.name + "' is exposed at " +
                               std::to_string(portEndpoints) +
                               " ports (max 1 — tie ports with an explicit 0 V source)");
    }
    return problems;
}

} // namespace CIAS
