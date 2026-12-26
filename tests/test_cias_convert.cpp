// Catch2 tests for CiasCircuitConverter — the PEAS-atom -> SPICE emitter.
//
// Contract under test (post-2026-07 rewrite):
//   * ideal R/C values come from inputs.designRequirements (resolve_dimensional_values order)
//   * semiconductors emit their spiceModel verbatim (no datasheet-derived fabrication)
//   * flux/charge ngspice sense polarity: port current ENTERS terminal 1 (H4 regression)
//   * analog blocks throw without a behavioral model (no fabricated ideal parts)
//   * source/switch natures emit V/I and S+SW cards
//   * VDMOS models get 3-node M cards; sec-sec coupling k = k_i * k_j
//   * unknown pins / double-port nets / corrupt magnetics data throw

//   * timeBase atoms (TDAS oscillator/timer/latch, PEAS-RFC 0001 §7) and the AAS sampleHold
//     emit one canonical template each; missing behavioral fields throw
//   * `time` passes through controlled-nature expressions unmangled (both dialects)

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <regex>
#include <algorithm>
#include "CiasCircuitConverter.hpp"

using json = nlohmann::json;
using Catch::Matchers::ContainsSubstring;

namespace {

json resistor_atom(double r) {
    return {{"resistor", json::object()},
            {"inputs", {{"designRequirements", {{"deviceType", "resistor"}, {"resistance", {{"nominal", r}}}}}}}};
}

json capacitor_atom(double c) {
    return {{"capacitor", json::object()},
            {"inputs", {{"designRequirements", {{"capacitance", {{"nominal", c}}}}}}}};
}

// One net landing on a component pin and exposing a same-named brick port.
json pin_port_net(const std::string& net, const std::string& comp,
                  const std::string& pin, const std::string& port) {
    return {{"name", net},
            {"endpoints", json::array({{{"component", comp}, {"pin", pin}}, {{"port", port}}})}};
}

json rc_circuit() {
    return {
        {"name", "rc"},
        {"ports", json::array({{{"name", "in"}}, {{"name", "out"}}, {{"name", "gnd"}}})},
        {"components", json::array({{{"name", "R1"}, {"data", resistor_atom(1000.0)}},
                                    {{"name", "C1"}, {"data", capacitor_atom(1e-6)}}})},
        {"connections", json::array({
            pin_port_net("nin", "R1", "1", "in"),
            {{"name", "mid"}, {"endpoints", json::array({{{"component", "R1"}, {"pin", "2"}},
                                                          {{"component", "C1"}, {"pin", "1"}},
                                                          {{"port", "out"}}})}},
            pin_port_net("ngnd", "C1", "2", "gnd"),
        })},
    };
}

std::string emit(const json& circuit, CIAS::CircuitSimulator target = CIAS::CircuitSimulator::Ngspice) {
    return CIAS::CiasCircuitConverter(target).to_subckt_json(circuit);
}

} // namespace

TEST_CASE("RC brick emits R and C cards from designRequirements", "[cias]") {
    const std::string net = emit(rc_circuit());
    CHECK_THAT(net, ContainsSubstring(".subckt rc in out gnd"));
    CHECK_THAT(net, ContainsSubstring("RR1 in out 1000"));
    CHECK_THAT(net, ContainsSubstring("CC1 out gnd 1e-06"));
    CHECK_THAT(net, ContainsSubstring(".ends rc"));
}

TEST_CASE("dimensionWithTolerance resolves min/max mean when nominal absent", "[cias]") {
    json c = rc_circuit();
    c["components"][0]["data"]["inputs"]["designRequirements"]["resistance"] =
        {{"minimum", 900.0}, {"maximum", 1100.0}};
    CHECK_THAT(emit(c), ContainsSubstring("RR1 in out 1000"));
}

TEST_CASE("0-ohm resistor maps to the negligible-value realization", "[cias]") {
    json c = rc_circuit();
    c["components"][0]["data"]["inputs"]["designRequirements"]["resistance"] = {{"nominal", 0.0}};
    CHECK_THAT(emit(c), ContainsSubstring("RR1 in out 1e-06"));
}

TEST_CASE("diode emits its spiceModel verbatim — no datasheet fabrication", "[cias]") {
    json diode = {{"semiconductor", {{"diode", {
                      {"spiceModel", {{"modelType", "D"},
                                      {"parameters", {{"Is", 1e-9}, {"N", 1.8}}}}}}}}},
                  {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "d1"},
              {"ports", json::array({{{"name", "a"}}, {{"name", "k"}}})},
              {"components", json::array({{{"name", "D5"}, {"data", diode}}})},
              {"connections", json::array({pin_port_net("na", "D5", "anode", "a"),
                                           pin_port_net("nk", "D5", "cathode", "k")})}};
    const std::string net = emit(c);
    CHECK_THAT(net, ContainsSubstring("DD5 a k MODEL_D5"));
    CHECK_THAT(net, ContainsSubstring(".model MODEL_D5 D(Is=1e-09 N=1.8 )"));
}

// A spiceModel is OPTIONAL for the two devices that have an ideal realization, and required
// for the two that do not. The test below used to assert that ANY semiconductor without one
// throws, which was the contract before model-less emission was introduced: rendering circuits
// that need not carry vendor models is the point of CIAS, so a diode now emits the ideal D
// template built from its electrical block. Both halves of the current rule are pinned here —
// the permissive one and the strict one — because a test that only checked the throw would go
// on passing if model-less emission silently stopped working.
TEST_CASE("a diode needs no spiceModel; a bjt does", "[cias]") {
    auto circ = [](const char* devKey, const char* name, json pins) {
        json dev = {{"semiconductor", {{devKey, json::object()}}},
                    {"inputs", {{"designRequirements", json::object()}}}};
        json ports = json::array(), conns = json::array();
        for (auto& p : pins) {
            ports.push_back({{"name", p[1].get<std::string>()}});
            conns.push_back(pin_port_net("n" + p[1].get<std::string>(), name,
                                         p[0].get<std::string>(), p[1].get<std::string>()));
        }
        return json{{"name", "c"}, {"ports", ports},
                    {"components", json::array({{{"name", name}, {"data", dev}}})},
                    {"connections", conns}};
    };
    // diode: no spiceModel is fine — an ideal D card and its .model are emitted.
    const std::string net = emit(circ("diode", "D1",
                                      json::array({{"anode", "a"}, {"cathode", "k"}})));
    CHECK_THAT(net, ContainsSubstring("DD1 a k "));
    CHECK_THAT(net, ContainsSubstring(".model"));

    // bjt: no ideal realization exists, so it must still refuse rather than invent one.
    // Since ABT #2705 a model-less bjt is emitted from the record's own polarity and h_FE; this
    // seed states neither, so it must refuse with the typed reason naming the missing polarity.
    const json bjt = circ("bjt", "Q1",
                          json::array({{"collector", "c"}, {"base", "b"}, {"emitter", "e"}}));
    bool threw = false;
    try {
        emit(bjt);
    } catch (const CIAS::CiasConversionError& e) {
        threw = true;
        CHECK(e.reason() == CIAS::CiasConversionReason::MissingField);
        CHECK(e.field() == "inputs.designRequirements.polarity");
    }
    CHECK(threw);
}

TEST_CASE("VDMOS mosfet emits a 3-node M card; other models 4-node", "[cias]") {
    auto mosfet_with = [](const std::string& mtype) {
        json m = {{"semiconductor", {{"mosfet", {{"spiceModel", {{"modelType", mtype}}}}}}},
                  {"inputs", {{"designRequirements", json::object()}}}};
        return json{{"name", "sw"},
                    {"ports", json::array({{{"name", "d"}}, {{"name", "g"}}, {{"name", "s"}}})},
                    {"components", json::array({{{"name", "Q1"}, {"data", m}}})},
                    {"connections", json::array({pin_port_net("nd", "Q1", "drain", "d"),
                                                 pin_port_net("ng", "Q1", "gate", "g"),
                                                 pin_port_net("ns", "Q1", "source", "s")})}};
    };
    CHECK_THAT(emit(mosfet_with("VDMOS")), ContainsSubstring("MQ1 d g s MODEL_Q1"));
    CHECK_THAT(emit(mosfet_with("NMOS")), ContainsSubstring("MQ1 d g s s MODEL_Q1"));
}

// A model-less MOSFET is an ngspice S switch controlled by its own gate-to-SOURCE voltage, with the
// polarity of its SAS channel (Alf, 2026-12-02). ngspice's switch is on when V(nc+) - V(nc-) > Vt:
//   nChannel -> nc+ = gate,   nc- = source, Vt = V_GS(th)    (on when Vgs >  Vt)
//   pChannel -> nc+ = source, nc- = gate,   Vt = |V_GS(th)|  (on when Vgs < -|Vt|)
// The control never names node 0, so a high-side switch is driven relative to its own source.
// A part (subType) or seed (designRequirements.channel) that does not state its channel is refused.
namespace {
json fet_circuit(const json& dev) {
    return json{{"name", "sw"},
                {"ports", json::array({{{"name", "d"}}, {{"name", "g"}}, {{"name", "s"}}})},
                {"components", json::array({{{"name", "Q1"}, {"data", dev}}})},
                {"connections", json::array({pin_port_net("nd", "Q1", "drain", "d"),
                                             pin_port_net("ng", "Q1", "gate", "g"),
                                             pin_port_net("ns", "Q1", "source", "s")})}};
}
// A seed states the design values it is simulated with (SAS onResistance / gateThresholdVoltage): the ideal
// switch's 0.01 ohm and 2.5 V, negative for a p-channel (the part-side sign convention).
json fet_seed(const char* channel) {
    json dr = {{"deviceType", "mosfet"}};
    if (channel) dr["channel"] = channel;
    dr["onResistance"] = 0.01;
    dr["gateThresholdVoltage"] = (channel && std::string(channel) == "pChannel") ? -2.5 : 2.5;
    return {{"semiconductor", {{"mosfet", json::object()}}}, {"inputs", {{"designRequirements", dr}}}};
}
json fet_part(const char* subType, double vth, double ron) {
    json part = json::object();
    if (subType) part["subType"] = subType;
    json mi;
    mi["name"] = "Acme";
    mi["datasheetInfo"]["part"] = part;
    mi["datasheetInfo"]["electrical"]["gateThresholdVoltage"]["nominal"] = vth;
    mi["datasheetInfo"]["electrical"]["onResistance"]["nominal"] = ron;
    return {{"semiconductor", {{"mosfet", {{"manufacturerInfo", mi}}}}}};
}
void check_refused(const json& dev, CIAS::CiasConversionReason reason, const std::string& field) {
    bool threw = false;
    try {
        emit(fet_circuit(dev));
    } catch (const CIAS::CiasConversionError& e) {
        threw = true;
        CHECK(e.reason() == reason);
        CHECK(e.field() == field);
    }
    CHECK(threw);
}
}  // namespace

TEST_CASE("a model-less mosfet is switched by its gate-to-source voltage with its channel's polarity",
          "[cias][mosfet-channel]") {
    SECTION("nChannel seed: on when V(g) - V(s) > Vt; the ideal Vt is unchanged") {
        const std::string net = emit(fet_circuit(fet_seed("nChannel")));
        CHECK_THAT(net, ContainsSubstring("SQ1 d s g s SW_Q1\n"));
        CHECK_THAT(net, ContainsSubstring(".model SW_Q1 SW(Vt=2.5 Vh=0.5 Ron=0.01 Roff=1e6)"));
    }
    SECTION("pChannel seed: on when V(s) - V(g) > |Vt|") {
        const std::string net = emit(fet_circuit(fet_seed("pChannel")));
        CHECK_THAT(net, ContainsSubstring("SQ1 d s s g SW_Q1\n"));
        CHECK_THAT(net, ContainsSubstring(".model SW_Q1 SW(Vt=2.5 Vh=0.5 Ron=0.01 Roff=1e6)"));
    }
    SECTION("nChannel part: its own V_GS(th) and R_DS(on)") {
        const std::string net = emit(fet_circuit(fet_part("nChannel", 3.1, 0.02)));
        CHECK_THAT(net, ContainsSubstring("SQ1 d s g s SW_Q1\n"));
        CHECK_THAT(net, ContainsSubstring(".model SW_Q1 SW(Vt=3.1 Vh=0.5 Ron=0.02 Roff=1e6)"));
    }
    SECTION("pChannel part: the printed negative V_GS(th) becomes the magnitude on the reversed control") {
        const std::string net = emit(fet_circuit(fet_part("pChannel", -1.8, 0.05)));
        CHECK_THAT(net, ContainsSubstring("SQ1 d s s g SW_Q1\n"));
        CHECK_THAT(net, ContainsSubstring(".model SW_Q1 SW(Vt=1.8 Vh=0.5 Ron=0.05 Roff=1e6)"));
    }
    SECTION("the control is referenced to the source, never to node 0") {
        for (const char* ch : {"nChannel", "pChannel"}) {
            const std::string net = emit(fet_circuit(fet_seed(ch)));
            CHECK_THAT(net, !ContainsSubstring(" 0 SW_Q1"));
        }
    }
    SECTION("a seed without designRequirements.channel is refused") {
        check_refused(fet_seed(nullptr), CIAS::CiasConversionReason::MissingField,
                      "inputs.designRequirements.channel");
    }
    SECTION("a part without part.subType is refused") {
        check_refused(fet_part(nullptr, 2.0, 0.01), CIAS::CiasConversionReason::MissingField,
                      "manufacturerInfo.datasheetInfo.part.subType");
    }
    SECTION("a powerBlock part is not one switch") {
        check_refused(fet_part("powerBlock", 2.0, 0.01), CIAS::CiasConversionReason::InvalidValue,
                      "manufacturerInfo.datasheetInfo.part.subType");
    }
}

TEST_CASE("a model-less mosfet states its on-resistance and gate threshold; no constant stands in",
          "[cias][mosfet-switch-values]") {
    auto without = [](const char* key) {
        json dev = fet_part("nChannel", 3.1, 0.02);
        dev["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase(key);
        return dev;
    };
    SECTION("a part without electrical.onResistance is refused") {
        check_refused(without("onResistance"), CIAS::CiasConversionReason::MissingField,
                      "manufacturerInfo.datasheetInfo.electrical.onResistance");
    }
    SECTION("a part without electrical.gateThresholdVoltage is refused") {
        check_refused(without("gateThresholdVoltage"), CIAS::CiasConversionReason::MissingField,
                      "manufacturerInfo.datasheetInfo.electrical.gateThresholdVoltage");
    }
    SECTION("a part whose gateThresholdVoltage has no nominal/minimum/maximum is refused") {
        json dev = fet_part("nChannel", 3.1, 0.02);
        dev["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["gateThresholdVoltage"] =
            json::object();
        check_refused(dev, CIAS::CiasConversionReason::InvalidValue,
                      "manufacturerInfo.datasheetInfo.electrical.gateThresholdVoltage");
    }
    SECTION("a seed (no electrical block) that states no design on-resistance is refused") {
        json seed = fet_seed("nChannel");
        seed["inputs"]["designRequirements"].erase("onResistance");
        check_refused(seed, CIAS::CiasConversionReason::MissingField, "inputs.designRequirements.onResistance");
    }
    SECTION("a seed that states no design gate threshold is refused") {
        json seed = fet_seed("nChannel");
        seed["inputs"]["designRequirements"].erase("gateThresholdVoltage");
        check_refused(seed, CIAS::CiasConversionReason::MissingField,
                      "inputs.designRequirements.gateThresholdVoltage");
    }
    SECTION("a seed whose design gate threshold is not a number is refused") {
        json seed = fet_seed("nChannel");
        seed["inputs"]["designRequirements"]["gateThresholdVoltage"] = "2.5";
        check_refused(seed, CIAS::CiasConversionReason::InvalidValue,
                      "inputs.designRequirements.gateThresholdVoltage");
    }
    SECTION("a bound part without an electrical block is refused, its design values do not stand in") {
        json dev = fet_part("nChannel", 3.1, 0.02);
        dev["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"].erase("electrical");
        dev["inputs"]["designRequirements"] = {{"deviceType", "mosfet"}, {"onResistance", 0.01},
                                               {"gateThresholdVoltage", 2.5}};
        check_refused(dev, CIAS::CiasConversionReason::MissingField,
                      "manufacturerInfo.datasheetInfo.electrical.onResistance");
    }
    SECTION("a bound part takes its own values even when design values are stated") {
        json dev = fet_part("nChannel", 3.1, 0.02);
        dev["inputs"]["designRequirements"] = {{"deviceType", "mosfet"}, {"onResistance", 0.01},
                                               {"gateThresholdVoltage", 2.5}};
        CHECK_THAT(emit(fet_circuit(dev)), ContainsSubstring(".model SW_Q1 SW(Vt=3.1 Vh=0.5 Ron=0.02 Roff=1e6)"));
    }
    SECTION("a seed is simulated with the design values it states") {
        json seed = fet_seed("nChannel");
        seed["inputs"]["designRequirements"]["onResistance"] = 0.02;
        seed["inputs"]["designRequirements"]["gateThresholdVoltage"] = 3.0;
        CHECK_THAT(emit(fet_circuit(seed)), ContainsSubstring(".model SW_Q1 SW(Vt=3 Vh=0.5 Ron=0.02 Roff=1e6)"));
    }
}

TEST_CASE("flux behavioral: ngspice sense is port-node-first (H4 sign regression)", "[cias]") {
    json beh = {{"behavioral", {{"nature", "flux"}, {"expression", "0.001*atan(i)"},
                                {"variableRange", {{"minimum", -10.0}, {"maximum", 10.0}}}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "sat"},
              {"ports", json::array({{{"name", "a"}}, {{"name", "b"}}})},
              {"components", json::array({{{"name", "L1"}, {"data", beh}}})},
              {"connections", json::array({pin_port_net("na", "L1", "1", "a"),
                                           pin_port_net("nb", "L1", "2", "b")})}};
    // The record states its current range; the largest slope of 0.001*atan(i) on [-10, 10] A is 1 mH at 0.
    const std::string net = emit(c);
    // The flux is held on a real capacitor (implicit), not V=ddt(...), in Norton form: S = 1/L_max = 1000 A/Wb,
    // Psi(0) = 0, Cpsi = 1/S, R0 = tau*S/2 = 5e-12, S/R0 = 2/tau = 2e14, 1/R0 = 2e11; E puts dPsi/dt across
    // a..b. The own current i is E's branch current, I(EL1) = the current entering pin 1 (from a through E
    // to b); no series terminal sense, no voltage source, no F/H is emitted.
    CHECK_THAT(net, ContainsSubstring(
        "BL1 0 psi__L1 I=2e+14*((0.001*atan(I(EL1)))-(0))\n"
        "Rb_L1 psi__L1 0 5e-12\n"
        "Cpsi_L1 psi__L1 psic__L1 0.001\n"
        "Rpsis_L1 psic__L1 0 5e-12\n"
        "EL1 a b psic__L1 0 2e+11\n"));
    CHECK(net.find("Vsense_") == std::string::npos);
    CHECK(net.find("Vpsisense_") == std::string::npos);
    CHECK(net.find("ddt(") == std::string::npos);
    // LTspice branch uses the native attribute with x as the branch current.
    CHECK_THAT(emit(c, CIAS::CircuitSimulator::Ltspice), ContainsSubstring("LL1 a b Flux=0.001*atan(x)"));
}

TEST_CASE("sibling current reference i(NAME) maps to I(VNAME)", "[cias]") {
    json src = {{"behavioral", {{"nature", "source"}, {"quantity", "voltage"},
                                {"across", json::array({"p", "n"})}, {"value", 0.0}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json beh = {{"behavioral", {{"nature", "flux"}, {"expression", "0.002*i(SNS)+0.001*i"},
                                {"variableRange", {{"minimum", -1.0}, {"maximum", 1.0}}}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "cpl"},
              {"ports", json::array({{{"name", "a"}}, {{"name", "b"}}, {{"name", "x"}}})},
              {"components", json::array({{{"name", "SNS"}, {"data", src}},
                                          {{"name", "L1"}, {"data", beh}}})},
              {"connections", json::array({pin_port_net("na", "L1", "1", "a"),
                                           pin_port_net("nb", "L1", "2", "b"),
                                           pin_port_net("nx", "SNS", "p", "x"),
                                           {{"name", "nsg"}, {"endpoints", json::array({
                                               {{"component", "SNS"}, {"pin", "n"}},
                                               {{"component", "L1"}, {"pin", "2"}}})}}})}};
    const std::string net = emit(c);
    CHECK_THAT(net, ContainsSubstring("VSNS x"));                      // 0 V ammeter source
    CHECK_THAT(net, ContainsSubstring("0.002*I(VSNS)+0.001*I(EL1)"));
}

TEST_CASE("switch nature emits S card with dialect-specific SW model", "[cias]") {
    json sw = {{"behavioral", {{"nature", "switch"},
                               {"across", json::array({"p", "n"})},
                               {"control", json::array({"cp", "cn"})},
                               {"ron", 0.05}, {"roff", 1e9}, {"vOn", 2.5}, {"vOff", 1.5}}},
               {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "swb"},
              {"ports", json::array({{{"name", "p"}}, {{"name", "n"}}, {{"name", "cp"}}, {{"name", "cn"}}})},
              {"components", json::array({{{"name", "S1"}, {"data", sw}}})},
              {"connections", json::array({pin_port_net("n1", "S1", "p", "p"),
                                           pin_port_net("n2", "S1", "n", "n"),
                                           pin_port_net("n3", "S1", "cp", "cp"),
                                           pin_port_net("n4", "S1", "cn", "cn")})}};
    CHECK_THAT(emit(c), ContainsSubstring(".model SWM_S1 SW(Ron=0.05 Roff=1000000000 Von=2.5 Voff=1.5)"));
    CHECK_THAT(emit(c, CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring(".model SWM_S1 SW(Ron=0.05 Roff=1000000000 Vt=2 Vh=0.5)"));
    json bad = c;
    bad["components"][0]["data"]["behavioral"]["vOn"] = 1.0;  // vOn <= vOff
    CHECK_THROWS_WITH(emit(bad), ContainsSubstring("vOn <= vOff"));
}

TEST_CASE("comparator without behavioral throws — no fabricated ideal part", "[cias]") {
    json cmp = {{"analog", {{"comparator", {{"manufacturerInfo", {{"name", "TI"}}}}}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "cb"},
              {"ports", json::array({{{"name", "o"}}})},
              {"components", json::array({{{"name", "U1"}, {"data", cmp}}})},
              {"connections", json::array({pin_port_net("no", "U1", "out", "o")})}};
    CHECK_THROWS_WITH(emit(c), ContainsSubstring("no behavioral block"));
}

TEST_CASE("comparator behavioral emits SW model; strict required fields", "[cias]") {
    auto circ = [](json behavioral) {
        json cmp = {{"analog", {{"comparator", {{"behavioral", behavioral}}}}},
                    {"inputs", {{"designRequirements", json::object()}}}};
        return json{{"name", "cb"},
                    {"ports", json::array({{{"name", "ip"}}, {{"name", "im"}}, {{"name", "o"}}})},
                    {"components", json::array({{{"name", "U1"}, {"data", cmp}}})},
                    {"connections", json::array({pin_port_net("n1", "U1", "inPlus", "ip"),
                                                 pin_port_net("n2", "U1", "inMinus", "im"),
                                                 pin_port_net("n3", "U1", "out", "o")})}};
    };
    const std::string net = emit(circ({{"outputHigh", 5.0}, {"outputLow", 0.0}, {"hysteresis", 0.01}}));
    CHECK_THAT(net, ContainsSubstring(".model CMP_U1 SW(Vt=0 Vh=0.01 Ron=1 Roff=1e9)"));
    CHECK_THROWS_WITH(emit(circ({{"outputLow", 0.0}})), ContainsSubstring("outputHigh"));
    CHECK_THROWS_WITH(emit(circ({{"outputHigh", 5.0}, {"outputLow", 0.0}, {"hysteresis", -0.1}})),
                      ContainsSubstring("negative hysteresis"));
}

TEST_CASE("integrator clamps are optional and one-sided", "[cias]") {
    auto circ = [](json behavioral) {
        json it = {{"analog", {{"integrator", {{"behavioral", behavioral}}}}},
                   {"inputs", {{"designRequirements", json::object()}}}};
        return json{{"name", "ib"},
                    {"ports", json::array({{{"name", "i"}}, {{"name", "o"}}})},
                    {"components", json::array({{{"name", "G1"}, {"data", it}}})},
                    {"connections", json::array({pin_port_net("n1", "G1", "in", "i"),
                                                 pin_port_net("n2", "G1", "out", "o")})}};
    };
    // Unclamped: plain integrator, output follows the state directly.
    const std::string plain = emit(circ({{"gain", 100.0}}));
    CHECK_THAT(plain, ContainsSubstring("BG1 o 0 V=V(G1__raw)"));
    // Upper clamp only: anti-windup references only the high side.
    const std::string hi = emit(circ({{"gain", 100.0}, {"outputHigh", 1.0}}));
    CHECK_THAT(hi, ContainsSubstring("V(G1__raw)>(1)"));
    CHECK(hi.find("<(") == std::string::npos);
    // Missing gain throws.
    CHECK_THROWS_WITH(emit(circ(json::object())), ContainsSubstring("gain"));
}

TEST_CASE("magnetic: sec-sec coupling is k_i*k_j and corrupt leakage throws", "[cias]") {
    auto circ = [](json dr) {
        json mag = {{"magnetic", json::object()}, {"inputs", {{"designRequirements", dr}}}};
        return json{{"name", "xfmr"},
                    {"ports", json::array({{{"name", "ps"}}, {{"name", "pe"}},
                                           {{"name", "s1s"}}, {{"name", "s1e"}},
                                           {{"name", "s2s"}}, {{"name", "s2e"}}})},
                    {"components", json::array({{{"name", "T1"}, {"data", mag}}})},
                    {"connections", json::array({pin_port_net("n1", "T1", "primary_start", "ps"),
                                                 pin_port_net("n2", "T1", "primary_end", "pe"),
                                                 pin_port_net("n3", "T1", "secondary1_start", "s1s"),
                                                 pin_port_net("n4", "T1", "secondary1_end", "s1e"),
                                                 pin_port_net("n5", "T1", "secondary2_start", "s2s"),
                                                 pin_port_net("n6", "T1", "secondary2_end", "s2e")})}};
    };
    json dr = {{"magnetizingInductance", {{"nominal", 1e-3}}},
               {"turnsRatios", json::array({2.0, 2.0})},
               // Lleak = Lp*(1-k^2) with k=0.8 -> Lleak = 0.36e-3
               {"leakageInductance", json::array({0.00036, 0.00036})}};
    const std::string net = emit(circ(dr));
    // The magnetic path names mutual couplings "<name>_<ij>" with the winding indices
    // CONCATENATED — KT1_01, not KT1_0_1. That spelling is deliberate and load-bearing:
    // Kirchhoff's decks and its MKF-equivalence tests are written against it. (The
    // coupledInductors path uses "<name>_<i>_<j>" instead; the two conventions disagree,
    // which is filed separately — it is not this test's business to reconcile them.)
    CHECK_THAT(net, ContainsSubstring("KT1_01 LT1_pri LT1_sec1 0.8"));
    // sec-sec: 0.8*0.8 = 0.64 (was min(k_i,k_j)=0.8 before the fix)
    CHECK_THAT(net, ContainsSubstring("KT1_12 LT1_sec1 LT1_sec2 0.64"));

    json bad = dr; bad["leakageInductance"] = json::array({0.002});  // > Lp
    CHECK_THROWS_WITH(emit(circ(bad)), ContainsSubstring("leakage inductance >= magnetizing"));
}

// ─────────────────────────────────────────────────────────────────────────────
// behavioral coupledInductors — N-winding inductance matrix -> L + K cards
// ─────────────────────────────────────────────────────────────────────────────

namespace {

// Brick with one coupledInductors component 'PF' whose winding pins are exposed at
// ports a1/b1, a2/b2, ... (winding<i>_start -> a<i>, winding<i>_end -> b<i>).
json coupled_circuit(json matrix, json seriesResistance = nullptr) {
    json beh = {{"nature", "coupledInductors"}, {"inductanceMatrix", matrix}};
    if (!seriesResistance.is_null()) beh["seriesResistance"] = seriesResistance;
    json comp = {{"behavioral", beh},
                 {"inputs", {{"designRequirements", json::object()}}}};
    const size_t n = matrix.size();
    json ports = json::array();
    json conns = json::array();
    for (size_t i = 1; i <= n; ++i) {
        const std::string idx = std::to_string(i);
        ports.push_back({{"name", "a" + idx}});
        ports.push_back({{"name", "b" + idx}});
        conns.push_back(pin_port_net("na" + idx, "PF", "winding" + idx + "_start", "a" + idx));
        conns.push_back(pin_port_net("nb" + idx, "PF", "winding" + idx + "_end", "b" + idx));
    }
    return {{"name", "pinfield"},
            {"ports", ports},
            {"components", json::array({{{"name", "PF"}, {"data", comp}}})},
            {"connections", conns}};
}

} // namespace

TEST_CASE("coupledInductors 2-winding: L cards + hand-computed k", "[cias][coupled]") {
    // k12 = 20n / sqrt(100n * 50n) = 20/sqrt(5000) = 0.2828427125 (10 significant digits).
    const json m = {{100e-9, 20e-9}, {20e-9, 50e-9}};
    const std::string net = emit(coupled_circuit(m));
    CHECK_THAT(net, ContainsSubstring("LPF_1 a1 b1 1e-07"));
    CHECK_THAT(net, ContainsSubstring("LPF_2 a2 b2 5e-08"));
    CHECK_THAT(net, ContainsSubstring("KPF_1_2 LPF_1 LPF_2 0.2828427125"));
    // LTspice: identical cards for |k| < 1.
    const std::string lt = emit(coupled_circuit(m), CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(lt, ContainsSubstring("KPF_1_2 LPF_1 LPF_2 0.2828427125"));
}

TEST_CASE("coupledInductors 3-winding: seriesResistance nodes, k values, M=0 pair skipped",
          "[cias][coupled]") {
    // k12 = 30n/sqrt(100n*400n) = 30/200 = 0.15; k23 = 60n/sqrt(400n*900n) = 60/600 = 0.1;
    // M13 = 0 -> no K card for the 1-3 pair.
    const json m = {{100e-9, 30e-9, 0.0}, {30e-9, 400e-9, 60e-9}, {0.0, 60e-9, 900e-9}};
    const std::string net = emit(coupled_circuit(m, {0.003, 0.005, 0.0}));
    CHECK_THAT(net, ContainsSubstring("RPF_1 a1 PF__w1 0.003"));
    CHECK_THAT(net, ContainsSubstring("LPF_1 PF__w1 b1 1e-07"));
    CHECK_THAT(net, ContainsSubstring("RPF_2 a2 PF__w2 0.005"));
    CHECK_THAT(net, ContainsSubstring("LPF_2 PF__w2 b2 4e-07"));
    // 0 Ohm entry -> the documented negligible-value realization (same as the 0-ohm resistor).
    CHECK_THAT(net, ContainsSubstring("RPF_3 a3 PF__w3 1e-06"));
    CHECK_THAT(net, ContainsSubstring("LPF_3 PF__w3 b3 9e-07"));
    CHECK_THAT(net, ContainsSubstring("KPF_1_2 LPF_1 LPF_2 0.15"));
    CHECK_THAT(net, ContainsSubstring("KPF_2_3 LPF_2 LPF_3 0.1"));
    CHECK(net.find("KPF_1_3") == std::string::npos);
}

TEST_CASE("coupledInductors k == 1: ngspice caps the EMITTED value, LTspice does not",
          "[cias][coupled]") {
    // M12 = sqrt(L11*L22) exactly -> k = 1: valid data, but ngspice cannot solve k == 1.
    const json m = {{100e-9, 100e-9}, {100e-9, 100e-9}};
    CHECK_THAT(emit(coupled_circuit(m)),
               ContainsSubstring("KPF_1_2 LPF_1 LPF_2 0.999999"));
    CHECK_THAT(emit(coupled_circuit(m), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("KPF_1_2 LPF_1 LPF_2 1"));
}

TEST_CASE("coupledInductors strict validation throws std::invalid_argument", "[cias][coupled]") {
    // Asymmetric matrix (beyond 1e-9 relative).
    CHECK_THROWS_AS(emit(coupled_circuit({{100e-9, 20e-9}, {21e-9, 50e-9}})),
                    std::invalid_argument);
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 20e-9}, {21e-9, 50e-9}})),
                      ContainsSubstring("asymmetric"));
    // |k| > 1: M12 = 80n > sqrt(100n*50n) = 70.7n.
    CHECK_THROWS_AS(emit(coupled_circuit({{100e-9, 80e-9}, {80e-9, 50e-9}})),
                    std::invalid_argument);
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 80e-9}, {80e-9, 50e-9}})),
                      ContainsSubstring("unphysical coupling"));
    // Negative / zero diagonal.
    CHECK_THROWS_AS(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9, -50e-9}})),
                    std::invalid_argument);
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9, -50e-9}})),
                      ContainsSubstring("non-positive self inductance"));
    CHECK_THROWS_WITH(emit(coupled_circuit({{0.0}})),
                      ContainsSubstring("non-positive self inductance"));
    // Non-square matrix.
    CHECK_THROWS_AS(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9}})),
                    std::invalid_argument);
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9}})),
                      ContainsSubstring("not square"));
    // seriesResistance length mismatch / negative value.
    CHECK_THROWS_AS(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9, 50e-9}}, {0.003})),
                    std::invalid_argument);
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9, 50e-9}}, {0.003})),
                      ContainsSubstring("seriesResistance has 1 entries"));
    CHECK_THROWS_WITH(emit(coupled_circuit({{100e-9, 20e-9}, {20e-9, 50e-9}}, {0.003, -0.1})),
                      ContainsSubstring("negative seriesResistance"));
}

TEST_CASE("unknown pin name in a connection throws instead of floating silently", "[cias]") {
    json c = rc_circuit();
    c["connections"][0]["endpoints"][0]["pin"] = "gat";  // typo
    CHECK_THROWS_WITH(emit(c), ContainsSubstring("unknown pin 'gat'"));
}

TEST_CASE("a net exposed at two ports throws", "[cias]") {
    json c = rc_circuit();
    c["connections"][0]["endpoints"].push_back({{"port", "gnd"}});
    CHECK_THROWS_WITH(emit(c), ContainsSubstring("exposed at two ports"));
}

// ─────────────────────────────────────────────────────────────────────────────
// TDAS time-base atoms + AAS sampleHold (PEAS-RFC 0001 §7)
// ─────────────────────────────────────────────────────────────────────────────

namespace {

json time_base_atom(const std::string& family, json behavioral) {
    return {{"timeBase", {{family, {{"behavioral", behavioral}}}}},
            {"inputs", {{"designRequirements", json::object()}}}};
}

// Oscillator brick: pins outPlus/outMinus at ports op/om (+ ctrlPlus/ctrlMinus at cp/cm).
json osc_circuit(json behavioral, bool vco = false) {
    json conns = json::array({pin_port_net("n1", "OSC", "outPlus", "op"),
                              pin_port_net("n2", "OSC", "outMinus", "om")});
    json ports = json::array({{{"name", "op"}}, {{"name", "om"}}});
    if (vco) {
        ports.push_back({{"name", "cp"}});
        ports.push_back({{"name", "cm"}});
        conns.push_back(pin_port_net("n3", "OSC", "ctrlPlus", "cp"));
        conns.push_back(pin_port_net("n4", "OSC", "ctrlMinus", "cm"));
    }
    return {{"name", "oscb"},
            {"ports", ports},
            {"components", json::array({{{"name", "OSC"},
                                         {"data", time_base_atom("oscillator", behavioral)}}})},
            {"connections", conns}};
}

json latch_circuit(json behavioral) {
    return {{"name", "latchb"},
            {"ports", json::array({{{"name", "sp"}}, {{"name", "sm"}}, {{"name", "rp"}},
                                   {{"name", "rm"}}, {{"name", "op"}}, {{"name", "om"}}})},
            {"components", json::array({{{"name", "L1"},
                                         {"data", time_base_atom("latch", behavioral)}}})},
            {"connections", json::array({pin_port_net("n1", "L1", "setPlus", "sp"),
                                         pin_port_net("n2", "L1", "setMinus", "sm"),
                                         pin_port_net("n3", "L1", "resetPlus", "rp"),
                                         pin_port_net("n4", "L1", "resetMinus", "rm"),
                                         pin_port_net("n5", "L1", "outPlus", "op"),
                                         pin_port_net("n6", "L1", "outMinus", "om")})}};
}

json timer_circuit(json behavioral, bool monostable) {
    json conns = json::array({pin_port_net("n1", "M1", "outPlus", "op"),
                              pin_port_net("n2", "M1", "outMinus", "om")});
    json ports = json::array({{{"name", "op"}}, {{"name", "om"}}});
    if (monostable) {
        ports.push_back({{"name", "tp"}});
        ports.push_back({{"name", "tm"}});
        conns.push_back(pin_port_net("n3", "M1", "trgPlus", "tp"));
        conns.push_back(pin_port_net("n4", "M1", "trgMinus", "tm"));
    }
    return {{"name", "timerb"},
            {"ports", ports},
            {"components", json::array({{{"name", "M1"},
                                         {"data", time_base_atom("timer", behavioral)}}})},
            {"connections", conns}};
}

json samplehold_circuit(json behavioral) {
    json sh = {{"analog", {{"sampleHold", {{"behavioral", behavioral}}}}},
               {"inputs", {{"designRequirements", json::object()}}}};
    return {{"name", "shb"},
            {"ports", json::array({{{"name", "i"}}, {{"name", "t"}}, {{"name", "o"}}})},
            {"components", json::array({{{"name", "U1"}, {"data", sh}}})},
            {"connections", json::array({pin_port_net("n1", "U1", "in", "i"),
                                         pin_port_net("n2", "U1", "trg", "t"),
                                         pin_port_net("n3", "U1", "out", "o")})}};
}

} // namespace

TEST_CASE("oscillator sawtooth: the printed rise and fall end on the printed period", "[cias][tbas][edges]") {
    // PMP11422, PMP8673, PMP21112, PMP21277: with 10 digits they missed it by 1e-16 to 4e-16 s.
    for (const double period : {3.333333333333e-06, 2.511111111111e-06, 6.711111111111e-06, 4.055555555556e-06}) {
        const std::string saw = emit(osc_circuit(
            {{"shape", "sawtooth"}, {"frequency", 1.0 / period}, {"amplitude", 1.0}, {"offset", 0.0}}));
        const auto at = saw.find("VOSC op om PULSE(");
        REQUIRE(at != std::string::npos);
        std::istringstream is(saw.substr(at + std::string("VOSC op om PULSE(").size()));
        double v1 = 0, v2 = 0, td = 0, tr = 0, tf = 0, pw = 0, per = 0;
        REQUIRE(is >> v1 >> v2 >> td >> tr >> tf >> pw >> per);
        CHECK(std::abs(tr + tf + pw - per) <= 1e-20);
    }
}

TEST_CASE("oscillator fixed sawtooth/triangle/square emit PULSE per span convention", "[cias][tbas]") {
    // sawtooth 100 kHz, amplitude 1, offset 0: rise = T - eps, fall = eps (eps = T/1000).
    const std::string saw = emit(osc_circuit(
        {{"shape", "sawtooth"}, {"frequency", 100000.0}, {"amplitude", 1.0}, {"offset", 0.0}}));
    CHECK_THAT(saw, ContainsSubstring("VOSC op om PULSE(0 1 0 9.990000000000001e-06 1e-08 0 1e-05)"));
    // LTspice PULSE card is identical.
    const std::string sawLt = emit(osc_circuit(
        {{"shape", "sawtooth"}, {"frequency", 100000.0}, {"amplitude", 1.0}, {"offset", 0.0}}),
        CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(sawLt, ContainsSubstring("VOSC op om PULSE(0 1 0 9.990000000000001e-06 1e-08 0 1e-05)"));
    // triangle 100 kHz, amplitude 2, offset 1 (span 1..3), phase pi/2 -> td = 2.5e-06:
    // rise = fall = T/2.
    const std::string tri = emit(osc_circuit(
        {{"shape", "triangle"}, {"frequency", 100000.0}, {"amplitude", 2.0}, {"offset", 1.0},
         {"phase", 1.5707963267948966}}));
    CHECK_THAT(tri, ContainsSubstring("VOSC op om PULSE(1 3 2.5e-06 5e-06 5e-06 0 1e-05)"));
    // square 100 kHz, duty 0.25: width = duty*T, edges = eps.
    const std::string sq = emit(osc_circuit(
        {{"shape", "square"}, {"frequency", 100000.0}, {"amplitude", 1.0}, {"offset", 0.0},
         {"dutyCycle", 0.25}}));
    CHECK_THAT(sq, ContainsSubstring("VOSC op om PULSE(0 1 0 1e-08 1e-08 2.5e-06 1e-05)"));
}

TEST_CASE("oscillator fixed sine emits SIN (ngspice) / SINE (LTspice), offset±amplitude", "[cias][tbas]") {
    json b = {{"shape", "sine"}, {"frequency", 100000.0}, {"amplitude", 0.5}, {"offset", 0.5}};
    CHECK_THAT(emit(osc_circuit(b)), ContainsSubstring("VOSC op om SIN(0.5 0.5 100000 0)"));
    CHECK_THAT(emit(osc_circuit(b), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("VOSC op om SINE(0.5 0.5 100000 0)"));
}

TEST_CASE("oscillator strict fields: square needs dutyCycle, others must not carry it", "[cias][tbas]") {
    CHECK_THROWS_WITH(emit(osc_circuit(
        {{"shape", "square"}, {"frequency", 1e5}, {"amplitude", 1.0}, {"offset", 0.0}})),
        ContainsSubstring("dutyCycle"));
    CHECK_THROWS_WITH(emit(osc_circuit(
        {{"shape", "sawtooth"}, {"frequency", 1e5}, {"amplitude", 1.0}, {"offset", 0.0},
         {"dutyCycle", 0.5}})),
        ContainsSubstring("shape is not 'square'"));
    CHECK_THROWS_WITH(emit(osc_circuit(
        {{"shape", "sawtooth"}, {"frequency", 1e5}, {"amplitude", 1.0}})),
        ContainsSubstring("offset"));
}

TEST_CASE("timeBase datasheet-only part throws — no fabricated ideal block", "[cias][tbas]") {
    json part = {{"timeBase", {{"oscillator", {{"manufacturerInfo", {{"name", "SiTime"}}}}}}},
                 {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "oscb"},
              {"ports", json::array({{{"name", "op"}}, {{"name", "om"}}})},
              {"components", json::array({{{"name", "OSC"}, {"data", part}}})},
              {"connections", json::array({pin_port_net("n1", "OSC", "outPlus", "op"),
                                           pin_port_net("n2", "OSC", "outMinus", "om")})}};
    CHECK_THROWS_WITH(emit(c), ContainsSubstring("no behavioral block"));
}

TEST_CASE("VCO emits the phase-accumulator template: 0-clamp and floor() wrap", "[cias][tbas]") {
    json b = {{"shape", "sawtooth"}, {"frequency", 100000.0}, {"amplitude", 1.0}, {"offset", 0.0},
              {"frequencyControl", {{"gain", 50000.0}}}};
    const std::string net = emit(osc_circuit(b, true));
    // Clamped instantaneous frequency charging the 1 F phase capacitor (V(ph) = cycles).
    CHECK_THAT(net, ContainsSubstring("BOSC_f 0 OSC__ph I=max(0,(100000)+(50000)*V(cp,cm))"));
    CHECK_THAT(net, ContainsSubstring("COSC_ph OSC__ph 0 1 IC=0"));
    // Shaping B-source wraps the phase with floor().
    CHECK_THAT(net, ContainsSubstring("BOSC op om V=(0)+(1)*(V(OSC__ph)-floor(V(OSC__ph)))"));
    // Sine VCO shapes with sin(2*pi*phase); LTspice keeps the same template.
    json bs = b; bs["shape"] = "sine";
    CHECK_THAT(emit(osc_circuit(bs, true)), ContainsSubstring("*sin(2*pi*(V(OSC__ph)-floor(V(OSC__ph))))"));
    const std::string lt = emit(osc_circuit(b, true), CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(lt, ContainsSubstring("I=max(0,(100000)+(50000)*V(cp,cm))"));
    // Missing gain throws.
    json bad = b; bad["frequencyControl"] = json::object();
    CHECK_THROWS_WITH(emit(osc_circuit(bad, true)), ContainsSubstring("gain"));
}

TEST_CASE("latch dominance decides the ternary nesting order", "[cias][tbas]") {
    json b = {{"setThreshold", 2.0}, {"resetThreshold", 1.0},
              {"outputHigh", 10.0}, {"outputLow", 0.0}, {"dominance", "reset"}};
    const std::string rd = emit(latch_circuit(b));
    // Reset-dominant: the RESET comparison is the OUTER ternary.
    CHECK_THAT(rd, ContainsSubstring(
        "BL1_st L1__d 0 V=(V(rp,rm)>(1))?(0):((V(sp,sm)>(2))?(1):((V(L1__q)>0.5)?(1):(0)))"));
    // 1 ns RC on the state node + linear 0/1 -> outputLow/outputHigh output stage.
    CHECK_THAT(rd, ContainsSubstring("RL1_st L1__d L1__q 1"));
    CHECK_THAT(rd, ContainsSubstring("CL1_st L1__q 0 1n"));
    CHECK_THAT(rd, ContainsSubstring("BL1 op om V=(0)+((10)-(0))*V(L1__q)"));
    json bs = b; bs["dominance"] = "set";
    CHECK_THAT(emit(latch_circuit(bs)), ContainsSubstring(
        "BL1_st L1__d 0 V=(V(sp,sm)>(2))?(1):((V(rp,rm)>(1))?(0):((V(L1__q)>0.5)?(1):(0)))"));
    // LTspice uses the if() idiom with the same ordering.
    CHECK_THAT(emit(latch_circuit(b), CIAS::CircuitSimulator::Ltspice), ContainsSubstring(
        "BL1_st L1__d 0 V=if(V(rp,rm)>(1),0,if(V(sp,sm)>(2),1,if(V(L1__q)>0.5,1,0)))"));
    json bad = b; bad.erase("dominance");
    CHECK_THROWS_WITH(emit(latch_circuit(bad)), ContainsSubstring("dominance"));
}

TEST_CASE("timer astable emits PULSE between outputLow/outputHigh", "[cias][tbas]") {
    json b = {{"mode", "astable"}, {"outputHigh", 10.0}, {"outputLow", 0.0},
              {"period", 2e-6}, {"dutyCycle", 0.5}};
    CHECK_THAT(emit(timer_circuit(b, false)),
               ContainsSubstring("VM1 op om PULSE(0 10 0 2e-09 2e-09 1e-06 2e-06)"));
    json bad = b; bad.erase("period");
    CHECK_THROWS_WITH(emit(timer_circuit(bad, false)), ContainsSubstring("period"));
}

TEST_CASE("timer monostable: retriggerable decides edge handling and ramp reset", "[cias][tbas]") {
    json b = {{"mode", "monostable"}, {"outputHigh", 10.0}, {"outputLow", 0.0},
              {"threshold", 2.5}, {"polarity", "risingEdge"}, {"onTime", 5e-6},
              {"retriggerable", false}};
    const std::string nr = emit(timer_circuit(b, true));
    // Trigger level, edge-detect RC, time ramp (1 V/s), discharge switch, output stage.
    CHECK_THAT(nr, ContainsSubstring("BM1_lvl M1__lvl 0 V=(V(tp,tm)>(2.5))?(1):(0)"));
    CHECK_THAT(nr, ContainsSubstring("RM1_ed M1__lvl M1__lvld 10"));
    CHECK_THAT(nr, ContainsSubstring("BM1_chg 0 M1__tr I=1e-9"));
    CHECK_THAT(nr, ContainsSubstring("CM1_tr M1__tr 0 1n"));
    CHECK_THAT(nr, ContainsSubstring("SM1_rst M1__tr 0 M1__rst 0 TMR_M1"));
    CHECK_THAT(nr, ContainsSubstring(".model TMR_M1 SW(Vt=0.5 Vh=0.2 Ron=1 Roff=1e9)"));
    CHECK_THAT(nr, ContainsSubstring("BM1 op om V=(0)+((10)-(0))*V(M1__q)"));
    // Non-retriggerable: edges only reach the IDLE branch; ramp discharges only while idle.
    CHECK_THAT(nr, ContainsSubstring(
        "BM1_st M1__d 0 V=(V(M1__q)>0.5)?((V(M1__tr)>=(5e-06))?(0):(1)):"
        "((V(M1__lvl)-V(M1__lvld)>0.5)?(1):(0))"));
    CHECK_THAT(nr, ContainsSubstring("BM1_rst M1__rst 0 V=(V(M1__q)<0.5)?(1):(0)"));
    // Retriggerable: an edge always (re)sets the state AND discharges the ramp.
    json br = b; br["retriggerable"] = true;
    const std::string rt = emit(timer_circuit(br, true));
    CHECK_THAT(rt, ContainsSubstring(
        "BM1_st M1__d 0 V=(V(M1__lvl)-V(M1__lvld)>0.5)?(1):"
        "((V(M1__q)>0.5)?((V(M1__tr)>=(5e-06))?(0):(1)):(0))"));
    CHECK_THAT(rt, ContainsSubstring(
        "BM1_rst M1__rst 0 V=(V(M1__lvl)-V(M1__lvld)>0.5)?(1):((V(M1__q)<0.5)?(1):(0))"));
    // fallingEdge flips the level comparison.
    json bf = b; bf["polarity"] = "fallingEdge";
    CHECK_THAT(emit(timer_circuit(bf, true)),
               ContainsSubstring("BM1_lvl M1__lvl 0 V=(V(tp,tm)<(2.5))?(1):(0)"));
    // Missing retriggerable throws (the two behaviors are a real design decision).
    json bad = b; bad.erase("retriggerable");
    CHECK_THROWS_WITH(emit(timer_circuit(bad, true)), ContainsSubstring("retriggerable"));
}

TEST_CASE("sampleHold emits switch + 1 nF hold cap + E-buffer per mode", "[cias][tbas]") {
    json b = {{"mode", "trackWhileActive"}, {"threshold", 2.5}, {"polarity", "activeHigh"}};
    const std::string trk = emit(samplehold_circuit(b));
    CHECK_THAT(trk, ContainsSubstring("BU1_ctl U1__ctl 0 V=(V(t)>(2.5))?(1):(0)"));
    CHECK_THAT(trk, ContainsSubstring("SU1 i U1__hold U1__ctl 0 SHM_U1"));
    CHECK_THAT(trk, ContainsSubstring("CU1_hold U1__hold 0 1n"));
    CHECK_THAT(trk, ContainsSubstring("EU1 o 0 U1__hold 0 1"));
    CHECK_THAT(trk, ContainsSubstring(".model SHM_U1 SW(Vt=0.5 Vh=0.2 Ron=1 Roff=1e9)"));
    // activeLow flips the trigger comparison; LTspice uses if().
    json bl = b; bl["polarity"] = "activeLow";
    CHECK_THAT(emit(samplehold_circuit(bl)), ContainsSubstring("V=(V(t)<(2.5))?(1):(0)"));
    CHECK_THAT(emit(samplehold_circuit(b), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("BU1_ctl U1__ctl 0 V=if(V(t)>(2.5),1,0)"));
    // sampleOnEdge adds the edge-detect RC and gates the switch on the edge pulse.
    json be = b; be["mode"] = "sampleOnEdge";
    const std::string edge = emit(samplehold_circuit(be));
    CHECK_THAT(edge, ContainsSubstring("BU1_lvl U1__lvl 0 V=(V(t)>(2.5))?(1):(0)"));
    CHECK_THAT(edge, ContainsSubstring("RU1_ed U1__lvl U1__lvld 10"));
    CHECK_THAT(edge, ContainsSubstring("BU1_ctl U1__ctl 0 V=(V(U1__lvl)-V(U1__lvld)>0.5)?(1):(0)"));
    // Missing threshold throws.
    json bad = b; bad.erase("threshold");
    CHECK_THROWS_WITH(emit(samplehold_circuit(bad)), ContainsSubstring("threshold"));
}

TEST_CASE("controlled-nature expressions pass `time` through unmangled", "[cias][tbas]") {
    json ctl = {{"behavioral", {{"nature", "controlled"},
                                {"output", {{"quantity", "voltage"},
                                            {"across", json::array({"p", "n"})},
                                            {"expression", "0.5+0.4*sin(2*pi*50*time)"}}}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "tsrc"},
              {"ports", json::array({{{"name", "p"}}, {{"name", "n"}}})},
              {"components", json::array({{{"name", "B1"}, {"data", ctl}}})},
              {"connections", json::array({pin_port_net("n1", "B1", "p", "p"),
                                           pin_port_net("n2", "B1", "n", "n")})}};
    CHECK_THAT(emit(c), ContainsSubstring("BB1 p n V=0.5+0.4*sin(2*pi*50*time)"));
    CHECK_THAT(emit(c, CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("BB1 p n V=0.5+0.4*sin(2*pi*50*time)"));
}

// ngspice smoke test — ngspice was on PATH when this test was written; if it has since
// disappeared the test FAILS loudly (never silently skips) per the house rule.
TEST_CASE("ngspice smoke: PWM duty cycle tracks the control voltage", "[cias][tbas][ngspice]") {
    if (std::system("which ngspice > /dev/null 2>&1") != 0)
        FAIL("ngspice not found on PATH — it was present when this smoke test was added");

    // TDAS sawtooth oscillator (100 kHz, 0..1 V ramp) + AAS comparator: classic voltage-mode
    // PWM. The comparator output is high while V(ctl) > V(ramp), so duty == vctl.
    json osc = time_base_atom("oscillator", {{"shape", "sawtooth"}, {"frequency", 100000.0},
                                             {"amplitude", 1.0}, {"offset", 0.0}});
    json cmp = {{"analog", {{"comparator", {{"behavioral", {{"outputHigh", 1.0},
                                                            {"outputLow", 0.0}}}}}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    json c = {{"name", "pwm"},
              {"ports", json::array()},
              {"components", json::array({{{"name", "OSC"}, {"data", osc}},
                                          {{"name", "CMP"}, {"data", cmp}}})},
              {"connections", json::array({
                  {{"name", "ramp"}, {"endpoints", json::array({
                      {{"component", "OSC"}, {"pin", "outPlus"}},
                      {{"component", "CMP"}, {"pin", "inMinus"}}})}},
                  {{"name", "0"}, {"endpoints", json::array({
                      {{"component", "OSC"}, {"pin", "outMinus"}}})}},
                  {{"name", "ctl"}, {"endpoints", json::array({
                      {{"component", "CMP"}, {"pin", "inPlus"}}})}},
                  {{"name", "pwm"}, {"endpoints", json::array({
                      {{"component", "CMP"}, {"pin", "out"}}})}}})}};
    const std::string cards =
        CIAS::CiasCircuitConverter(CIAS::CircuitSimulator::Ngspice)
            .to_cards(CIAS::CiasCircuit::from_json(c));

    namespace fs = std::filesystem;
    const std::string tag = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path cir = fs::temp_directory_path() / ("cias_pwm_smoke_" + tag + ".cir");
    const fs::path log = fs::temp_directory_path() / ("cias_pwm_smoke_" + tag + ".log");

    auto run_duty = [&](double vctl) -> double {
        {
            std::ofstream f(cir);
            REQUIRE(f.good());
            f << "* CIAS PWM smoke (emitted by CiasCircuitConverter)\n"
              << "Vctl ctl 0 DC " << vctl << "\n"
              << cards
              << ".tran 0.01u 200u 100u\n"
              << ".meas tran davg AVG V(pwm) from=100u to=200u\n"
              << ".end\n";
        }
        const std::string cmd = "ngspice -b " + cir.string() + " > " + log.string() + " 2>&1";
        REQUIRE(std::system(cmd.c_str()) == 0);
        std::ifstream lf(log);
        std::string line;
        while (std::getline(lf, line)) {
            const auto pos = line.find("davg");
            if (pos != std::string::npos) {
                const auto eq = line.find('=', pos);
                REQUIRE(eq != std::string::npos);
                return std::stod(line.substr(eq + 1));
            }
        }
        FAIL("ngspice produced no 'davg' measurement — deck: " + cir.string());
        return 0.0;
    };

    // Average of a 0/1 PWM wave over whole periods IS the duty cycle. Tolerance 5%.
    const double d25 = run_duty(0.25);
    CHECK(std::abs(d25 - 0.25) < 0.05);
    const double d70 = run_duty(0.70);
    CHECK(std::abs(d70 - 0.70) < 0.05);
    fs::remove(cir);
    fs::remove(log);
}

TEST_CASE("structural validator flags double-port nets", "[cias]") {
    json c = rc_circuit();
    c["connections"][0]["endpoints"].push_back({{"port", "gnd"}});
    auto problems = CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(c));
    bool found = false;
    for (const auto& p : problems) found |= p.find("exposed at 2 ports") != std::string::npos;
    CHECK(found);
}

// ---------------------------------------------------------------------------
// ABT #540 — two drifts between this library and the schemas it mirrors.
// Both were found by review, confirmed by direct test, and are pinned here so
// they cannot come back.
// ---------------------------------------------------------------------------

// PEAS/schemas/peas.json, the file the generated discriminator list was read from: CMakeLists.txt
// passes its absolute path, so the tests that read it cannot skip from a build directory.
static std::filesystem::path peas_schema_path() {
    return std::filesystem::path(CIAS_PEAS_JSON);
}

TEST_CASE("validate_cias_structure knows every PEAS discriminator", "[cias][drift]") {
    // validate_cias_structure's discriminator list (generated from peas.json at configure time)
    // must accept every peas.json top-level oneOf discriminator.
    // It did not: 'thermistor' was absent, so a valid inline PEAS thermistor came back as
    // "0 discriminators (expected exactly 1)". That list decides whether a component is
    // well-formed, and TAS's changed_records_gate now runs it over every brick in the
    // catalogue, so a gap in it is a gate reporting a defect that does not exist.
    const std::filesystem::path ps = peas_schema_path();
    REQUIRE(std::filesystem::exists(ps));
    std::ifstream in(ps);
    REQUIRE(in);
    json peas = json::parse(in);

    std::vector<std::string> discriminators;
    for (const auto& branch : peas.at("oneOf"))
        for (const auto& req : branch.at("required"))
            if (req.get<std::string>() != "inputs") discriminators.push_back(req.get<std::string>());
    REQUIRE(discriminators.size() >= 10);

    // Every PEAS discriminator must survive structural validation on a minimal brick.
    for (const std::string& d : discriminators) {
        json brick = json::parse(R"json({"name":"drift","ports":[{"name":"a"},{"name":"b"}],
          "components":[{"name":"X1","data":{"inputs":{"designRequirements":{"name":"x"}}}}],
          "connections":[
            {"name":"n1","endpoints":[{"component":"X1","pin":"1"},{"port":"a"}]},
            {"name":"n2","endpoints":[{"component":"X1","pin":"2"},{"port":"b"}]}]})json");
        brick["components"][0]["data"][d] = json::object();
        const auto problems =
            CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(brick));
        INFO("PEAS discriminator '" << d << "' rejected by validate_cias_structure");
        CHECK(problems.empty());
    }
}

TEST_CASE("the component data oneOf stays disjoint", "[cias][drift]") {
    // CIAS.json's `data` is oneOf[ PEAS document | URI string ] with NO const
    // discriminator. That is safe only because peas.json pins a top-level object type, so
    // a string can never satisfy the PEAS branch. If PEAS ever drops that pin, every
    // URI-form component in the catalogue starts failing oneOf — silently, at load time,
    // far from the change that caused it. Pin the assumption here.
    const std::filesystem::path ps = peas_schema_path();
    REQUIRE(std::filesystem::exists(ps));
    std::ifstream in(ps);
    REQUIRE(in);
    json peas = json::parse(in);
    REQUIRE(peas.contains("type"));
    CHECK(peas.at("type").get<std::string>() == "object");
}

TEST_CASE("a brick round-trips its provenance", "[cias][provenance]") {
    // CiasCircuit had no provenance member, so from_json -> to_json SILENTLY dropped the
    // field. 7,554 connector pin-field bricks carry it, and for a derived artifact it is
    // the entire assumption record.
    json brick = json::parse(R"json({"name":"p","ports":[{"name":"a"},{"name":"b"}],
      "components":[{"name":"R1","data":{"resistor":{},
        "inputs":{"designRequirements":{"resistance":{"nominal":50}}}}}],
      "connections":[
        {"name":"n1","endpoints":[{"component":"R1","pin":"1"},{"port":"a"}]},
        {"name":"n2","endpoints":[{"component":"R1","pin":"2"},{"port":"b"}]}],
      "provenance":[{"source":"derived","sourceName":"gen.py","retrievedDate":"2026-08-02",
                     "derivation":"L_ii = (mu0*l/2pi)*(ln(2l/r)-1)"}]})json");

    const json out = CIAS::CiasCircuit::from_json(brick).to_json();
    REQUIRE(out.contains("provenance"));
    CHECK(out["provenance"] == brick["provenance"]);
    CHECK(out["provenance"][0]["derivation"].get<std::string>()
              == "L_ii = (mu0*l/2pi)*(ln(2l/r)-1)");
}

TEST_CASE("a brick without provenance does not grow a null one", "[cias][provenance]") {
    // Emitting an explicit null would turn "no trail" into "the trail is null", and
    // CIAS.json has no default for the field.
    json brick = json::parse(R"json({"name":"q","ports":[{"name":"a"},{"name":"b"}],
      "components":[{"name":"R1","data":{"resistor":{},
        "inputs":{"designRequirements":{"resistance":{"nominal":50}}}}}],
      "connections":[
        {"name":"n1","endpoints":[{"component":"R1","pin":"1"},{"port":"a"}]},
        {"name":"n2","endpoints":[{"component":"R1","pin":"2"},{"port":"b"}]}]})json");
    const json out = CIAS::CiasCircuit::from_json(brick).to_json();
    CHECK_FALSE(out.contains("provenance"));
}

TEST_CASE("a brick round-trips its schemaVersion, and grows none", "[cias][schemaVersion]") {
    json brick = json::parse(R"json({"name":"v","ports":[{"name":"a"}],"components":[],
      "connections":[]})json");
    CHECK_FALSE(CIAS::CiasCircuit::from_json(brick).to_json().contains("schemaVersion"));
    brick["schemaVersion"] = "1.2.3";
    CHECK(CIAS::CiasCircuit::from_json(brick).to_json().at("schemaVersion") == "1.2.3");
}

TEST_CASE("an unresolved catalogue URI says so, and names itself", "[cias][uri]") {
    // Legal CIAS, not corruption: it simply has to be resolved before emission. The old
    // message ("has no PEAS data object") read like the brick was broken.
    json brick = json::parse(R"json({"name":"u","ports":[{"name":"a"},{"name":"b"}],
      "components":[{"name":"Qh","data":"TAS/data/mosfets.ndjson?partNumber=C3M0032120K"}],
      "connections":[
        {"name":"n1","endpoints":[{"component":"Qh","pin":"drain"},{"port":"a"}]},
        {"name":"n2","endpoints":[{"component":"Qh","pin":"source"},{"port":"b"}]}]})json");

    // structurally fine — a URI component is a legal placement
    CHECK(CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(brick)).empty());

    CIAS::CiasCircuitConverter conv(CIAS::CircuitSimulator::Ngspice);
    REQUIRE_THROWS_WITH(conv.to_subckt_json(brick),
                        Catch::Matchers::ContainsSubstring("unresolved catalogue reference") &&
                        Catch::Matchers::ContainsSubstring("C3M0032120K"));
}

TEST_CASE("magnetic: a winding count that would make K-card names ambiguous is refused",
          "[cias]") {
    // "K<name>_<ij>" concatenates the two winding indices with no separator, so it stops
    // being decodable once an index reaches two digits. The danger is not unreadability:
    // two DISTINCT pairs can land on one SPICE element name, and a duplicate K card does
    // not error — the later silently replaces the earlier, leaving windings uncoupled or
    // coupled to the wrong partner. Ten windings (indices 0..9) is the last safe width.
    auto xfmr = [](size_t secondaries) {
        json ports = json::array(), conns = json::array();
        auto add = [&](const std::string& pin, const std::string& port) {
            ports.push_back({{"name", port}});
            conns.push_back(pin_port_net("n" + port, "T1", pin, port));
        };
        add("primary_start", "ps");
        add("primary_end", "pe");
        json ratios = json::array(), leak = json::array();
        for (size_t s = 1; s <= secondaries; ++s) {
            add("secondary" + std::to_string(s) + "_start", "s" + std::to_string(s) + "s");
            add("secondary" + std::to_string(s) + "_end", "s" + std::to_string(s) + "e");
            ratios.push_back(2.0);
            leak.push_back(0.00036);
        }
        json mag = {{"magnetic", json::object()},
                    {"inputs", {{"designRequirements",
                                 {{"magnetizingInductance", {{"nominal", 1e-3}}},
                                  {"turnsRatios", ratios},
                                  {"leakageInductance", leak}}}}}};
        return json{{"name", "x"}, {"ports", ports},
                    {"components", json::array({{{"name", "T1"}, {"data", mag}}})},
                    {"connections", conns}};
    };
    // 10 windings: every index is one digit, so the names stay decodable.
    CHECK_NOTHROW(emit(xfmr(9)));
    // 11 windings: index 10 appears and the format can no longer be trusted.
    CHECK_THROWS_WITH(emit(xfmr(10)), ContainsSubstring("ambiguous beyond ten"));
}

TEST_CASE("magnetic MKF_MODEL path reads outputs.spiceSubcircuit (ABT #947)", "[cias]") {
    // The pre-fitted subcircuit reference lives in the PEAS component's open `outputs` bag --
    // the only home the schemas allow. magnetic.modelOutputs is FORBIDDEN by the closed MAS
    // schema, and anything still writing it must hear so loudly rather than silently fall to
    // the ideal path.
    json mag = {{"magnetic", {{"name", "m"}}},
                {"inputs", {{"designRequirements",
                             {{"magnetizingInductance", {{"nominal", 1e-6}}},
                              {"turnsRatios", json::array()}}}}},
                {"outputs", {{"spiceSubcircuit", {{"reference", "WE_123"}}}}}};
    json c = {{"name", "b"},
              {"ports", json::array({{{"name", "p"}}, {{"name", "n"}}})},
              {"components", json::array({{{"name", "L1"}, {"data", mag}}})},
              {"connections",
               json::array({pin_port_net("np", "L1", "primary_start", "p"),
                            pin_port_net("nn", "L1", "primary_end", "n")})}};
    const std::string net = emit(c);
    // The winding enters through a 0 V sense source, so its current is observable (an X instance
    // exposes no branch of its own), named like the ideal path's winding inductor.
    CHECK_THAT(net, ContainsSubstring("VLL1_pri_sense p p__L1_pri_sense 0"));
    CHECK_THAT(net, ContainsSubstring("XL1 p__L1_pri_sense n WE_123"));

    json bad = c;
    bad["components"][0]["data"].erase("outputs");
    bad["components"][0]["data"]["magnetic"]["modelOutputs"] =
        {{"spiceSubcircuit", {{"reference", "WE_123"}}}};
    CHECK_THROWS_WITH(emit(bad), ContainsSubstring("ABT #947"));
}

// ---------------------------------------------------------------------------
// The capacitor's source of truth, in order (ABT #1136).
//
// A catalogue capacitor is the thing being simulated; a designRequirements
// capacitance is what somebody asked for before there was a part. Reading only
// the requirement made a real part unlowerable — a TAS capacitor has no
// `inputs` at all — and emitted an ideal C for one that could be lowered,
// discarding an ESR and ESL the record states.
// ---------------------------------------------------------------------------
namespace {
// `data` is a whole PEAS document: the discriminator key and `inputs` are
// SIBLINGS ({capacitor:{…}, inputs:{…}}), which is the shape capacitor_atom
// above builds and the shape a TAS catalogue record arrives in (minus inputs).
json cap_brick_data(json data) {
    return json{
        {"name", "cb"},
        {"ports", json::array({json{{"name", "a"}}, json{{"name", "b"}}})},
        {"components", json::array({json{{"name", "C1"}, {"data", std::move(data)}}})},
        {"connections", json::array({pin_port_net("na", "C1", "1", "a"),
                                     pin_port_net("nb", "C1", "2", "b")})},
    };
}
json cap_brick(json capacitor) {
    return cap_brick_data(json{{"capacitor", std::move(capacitor)}});
}
json part_with(json datasheet_info) {
    return json{{"manufacturerInfo",
                 json{{"name", "Wurth Elektronik"},
                      {"reference", "885342208014"},
                      {"datasheetInfo", std::move(datasheet_info)}}}};
}
}  // namespace

TEST_CASE("capacitor: modelParams win — Rs and Ls in series, Riso shunting", "[cias]") {
    const std::string net = emit(cap_brick(part_with(json{
        {"electrical", json{{"capacitance", 2.2e-8}, {"esr", 0.787}}},
        {"modelParams", json{{"rs", 0.0616}, {"cs", 2.2e-8}, {"ls", 4.768e-10},
                             {"riso", 4.54e9}}}})));
    CHECK_THAT(net, ContainsSubstring("RC1_esr a "));
    CHECK_THAT(net, ContainsSubstring("0.0616"));
    CHECK_THAT(net, ContainsSubstring("LC1_esl "));
    CHECK_THAT(net, ContainsSubstring("4.768e-10"));
    CHECK_THAT(net, ContainsSubstring("CC1 "));
    CHECK_THAT(net, ContainsSubstring("RC1_iso "));
    // the equivalent circuit's own Cs, not the electrical block's rated value
    CHECK_THAT(net, ContainsSubstring("2.2e-08"));
    // and the electrical ESR is NOT also emitted — one resistor, from modelParams
    CHECK_THAT(net, !ContainsSubstring("0.787"));
}

TEST_CASE("capacitor: no modelParams falls back to the datasheet, ESR included",
          "[cias]") {
    const std::string net = emit(cap_brick(part_with(json{
        {"electrical", json{{"capacitance", 2.2e-8}, {"esr", 0.787}}}})));
    CHECK_THAT(net, ContainsSubstring("RC1_esr a "));
    CHECK_THAT(net, ContainsSubstring("0.787"));
    CHECK_THAT(net, ContainsSubstring("CC1 "));
    CHECK_THAT(net, ContainsSubstring("2.2e-08"));
    // nothing states an ESL, so no inductor is invented
    CHECK_THAT(net, !ContainsSubstring("LC1_esl"));
    CHECK_THAT(net, !ContainsSubstring("RC1_iso"));
}

TEST_CASE("capacitor: a datasheet with no ESR emits the capacitor alone", "[cias]") {
    const std::string net = emit(cap_brick(part_with(json{
        {"electrical", json{{"capacitance", 2.2e-8}}}})));
    CHECK_THAT(net, ContainsSubstring("CC1 a b 2.2e-08"));
    CHECK_THAT(net, !ContainsSubstring("RC1_esr"));
    CHECK_THAT(net, !ContainsSubstring("LC1_esl"));
}

TEST_CASE("capacitor: no part data at all falls back to the requirement", "[cias]") {
    const std::string net = emit(cap_brick_data(capacitor_atom(1e-6)));
    CHECK_THAT(net, ContainsSubstring("CC1 a b 1e-06"));
    CHECK_THAT(net, !ContainsSubstring("RC1_esr"));
}

TEST_CASE("capacitor: neither a datasheet nor a requirement throws", "[cias]") {
    CHECK_THROWS_WITH(
        emit(cap_brick(json{{"manufacturerInfo",
                             json{{"name", "ACME"}, {"reference", "NOTHING"}}}})),
        ContainsSubstring("states no capacitance"));
}

TEST_CASE("capacitor: a part that also carries inputs still prefers the part", "[cias]") {
    // the case the old order got backwards
    json data{{"capacitor", part_with(json{{"electrical",
                  json{{"capacitance", 2.2e-8}, {"esr", 0.787}}}})}};
    data["inputs"]["designRequirements"]["capacitance"] = 1e-6;
    const std::string net = emit(cap_brick_data(data));
    CHECK_THAT(net, ContainsSubstring("2.2e-08"));
    CHECK_THAT(net, !ContainsSubstring("1e-06"));
    CHECK_THAT(net, ContainsSubstring("RC1_esr"));
}

// ---------------------------------------------------------------------------
// The resistor follows the capacitor's order, for the same reason (ABT #1136).
// ---------------------------------------------------------------------------
namespace {
json res_brick_data(json data) {
    return json{
        {"name", "rb"},
        {"ports", json::array({json{{"name", "a"}}, json{{"name", "b"}}})},
        {"components", json::array({json{{"name", "R1"}, {"data", std::move(data)}}})},
        {"connections", json::array({pin_port_net("na", "R1", "1", "a"),
                                     pin_port_net("nb", "R1", "2", "b")})},
    };
}
json res_part(json datasheet_info) {
    return json{{"resistor",
                 json{{"manufacturerInfo",
                       json{{"name", "Yageo"}, {"reference", "RC0402FR-0710KL"},
                            {"datasheetInfo", std::move(datasheet_info)}}}}}};
}
}  // namespace

TEST_CASE("resistor: modelParams win, and carry their temperature coefficients",
          "[cias]") {
    const std::string net = emit(res_brick_data(res_part(json{
        {"electrical", json{{"resistance", 4700.0}}},
        {"modelParams", json{{"r", 10000.0}, {"tcr1", 1e-4}, {"tcr2", 2e-7}}}})));
    CHECK_THAT(net, ContainsSubstring("RR1 a b 10000"));
    CHECK_THAT(net, ContainsSubstring("TC1=0.0001"));
    CHECK_THAT(net, ContainsSubstring("TC2=2e-07"));
    CHECK_THAT(net, !ContainsSubstring("4700"));
}

TEST_CASE("resistor: no modelParams falls back to the datasheet resistance", "[cias]") {
    const std::string net = emit(res_brick_data(res_part(json{
        {"electrical", json{{"resistance", 4700.0}}}})));
    CHECK_THAT(net, ContainsSubstring("RR1 a b 4700"));
    // nothing states a coefficient, so none is invented
    CHECK_THAT(net, !ContainsSubstring("TC1="));
}

TEST_CASE("resistor: no part data at all falls back to the requirement", "[cias]") {
    CHECK_THAT(emit(res_brick_data(resistor_atom(1000.0))),
               ContainsSubstring("RR1 a b 1000"));
}

TEST_CASE("resistor: neither a datasheet nor a requirement throws", "[cias]") {
    CHECK_THROWS_WITH(
        emit(res_brick_data(json{{"resistor",
                                  json{{"manufacturerInfo",
                                        json{{"name", "ACME"}, {"reference", "N"}}}}}})),
        ContainsSubstring("states no resistance"));
}

TEST_CASE("resistor: a part that also carries inputs still prefers the part", "[cias]") {
    json data = res_part(json{{"electrical", json{{"resistance", 4700.0}}}});
    data["inputs"]["designRequirements"]["resistance"] = 1000.0;
    const std::string net = emit(res_brick_data(data));
    CHECK_THAT(net, ContainsSubstring("RR1 a b 4700"));
    CHECK_THAT(net, !ContainsSubstring("RR1 a b 1000"));
}

// ---------------------------------------------------------------------------
// A magnetic states its own inductance, winding resistance and self-resonance.
// Before this, a catalogue magnetic could not be lowered AT ALL: nsec was read
// from d.at("inputs") before either emission path, so a part with no `inputs`
// died there — including one carrying a complete MKF subcircuit, which needs no
// requirement whatsoever.
// ---------------------------------------------------------------------------
namespace {
json mag_brick_data(json data) {
    return json{
        {"name", "mb"},
        {"ports", json::array({json{{"name", "a"}}, json{{"name", "b"}}})},
        {"components", json::array({json{{"name", "L1"}, {"data", std::move(data)}}})},
        {"connections", json::array({pin_port_net("na", "L1", "primary_start", "a"),
                                     pin_port_net("nb", "L1", "primary_end", "b")})},
    };
}
json mag_part(json electrical) {
    return json{{"magnetic",
                 json{{"manufacturerInfo",
                       json{{"name", "Wurth Elektronik"}, {"reference", "74438356010"},
                            {"datasheetInfo",
                             json{{"electrical", json::array({std::move(electrical)})}}}}}}}};
}
}  // namespace

TEST_CASE("magnetic: a catalogue part lowers with no inputs at all", "[cias]") {
    const std::string net = emit(mag_brick_data(mag_part(json{
        {"subtype", "inductor"}, {"inductance", 1e-6}})));
    CHECK_THAT(net, ContainsSubstring("LL1 a b 1e-06"));
}

TEST_CASE("magnetic: winding resistance and self-resonance are emitted when stated",
          "[cias]") {
    const std::string net = emit(mag_brick_data(mag_part(json{
        {"subtype", "inductor"},
        {"inductance", 1e-6},
        {"dcResistance", 0.012},
        {"selfResonantFrequency", 60e6}})));
    CHECK_THAT(net, ContainsSubstring("RL1_rdc a "));
    CHECK_THAT(net, ContainsSubstring("0.012"));
    // Cp = 1/((2*pi*60e6)^2 * 1e-6) = 7.036e-12
    CHECK_THAT(net, ContainsSubstring("CL1_cp a b 7.036"));
}

TEST_CASE("magnetic: no stated Rdc or SRF emits neither", "[cias]") {
    const std::string net = emit(mag_brick_data(mag_part(json{
        {"subtype", "inductor"}, {"inductance", 1e-6}})));
    CHECK_THAT(net, !ContainsSubstring("RL1_rdc"));
    CHECK_THAT(net, !ContainsSubstring("CL1_cp"));
}

TEST_CASE("magnetic: a measured L(I) curve becomes an odd flux table", "[cias]") {
    const std::string net = emit(mag_brick_data(mag_part(json{
        {"subtype", "inductor"},
        {"inductance", 1e-6},
        {"inductancePoints", json::array({
            json{{"inductance", 1e-6}, {"current", 0}},
            json{{"inductance", 9.964e-7}, {"current", 1.75}},
            json{{"inductance", 6e-7}, {"current", 14.3}}})}})));
    // The flux table is held on a real capacitor (implicit), not V=ddt(pwl(...)), in Norton form. S = 1/L_max:
    // the table's segment inductances (trapezoid) are 0.9982 uH and 0.7982 uH, so L_max = 0.9982 uH,
    // S = 1001803.246 A/Wb, Cpsi = L_max; R0 = tau*S/2 = 5.009016e-9, 1/R0 = 199640000.
    CHECK_THAT(net, ContainsSubstring("BL1 0 psi__L1 I=2e+14*((pwl(I(EL1), -14.3, -1.176426e-05, "));
    CHECK_THAT(net, ContainsSubstring(
        "14.3, 1.176426e-05))-(0))\n"
        "Rb_L1 psi__L1 0 5.009016229e-09\n"
        "Cpsi_L1 psi__L1 psic__L1 9.982e-07\n"
        "Rpsis_L1 psic__L1 0 5.009016229e-09\n"
        "EL1 a b psic__L1 0 199640000\n"));
    CHECK(net.find("ddt(") == std::string::npos);
    CHECK(net.find("Vsense_") == std::string::npos);
    CHECK(net.find("Vpsisense_") == std::string::npos);
    // odd: the negative half mirrors the positive one
    CHECK_THAT(net, ContainsSubstring("-14.3"));
    CHECK_THAT(net, ContainsSubstring("14.3"));
    // and saturation puts the flux BELOW the linear L*I of 1.43e-05
    CHECK_THAT(net, !ContainsSubstring("1.43e-05"));
}

TEST_CASE("magnetic: LTspice takes the native Flux= attribute", "[cias]") {
    const std::string net = emit(mag_brick_data(mag_part(json{
        {"subtype", "inductor"},
        {"inductance", 1e-6},
        {"inductancePoints", json::array({
            json{{"inductance", 1e-6}, {"current", 0}},
            json{{"inductance", 6e-7}, {"current", 14.3}}})}})),
        CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(net, ContainsSubstring("Flux=table(x,"));
    CHECK_THAT(net, !ContainsSubstring("ddt("));
}

TEST_CASE("magnetic: a part stating nothing at all throws, naming where it looked",
          "[cias]") {
    CHECK_THROWS_WITH(
        emit(mag_brick_data(json{{"magnetic",
                                  json{{"manufacturerInfo", json{{"name", "ACME"}}}}}})),
        ContainsSubstring("states no inductance"));
}

// ---------------------------------------------------------------------------
// Diode junction capacitance: stated at a reverse bias V_R, emitted as the CJO that gives that
// value at V_R under the card's own law C_j(V_R) = CJO / (1 + V_R/VJ)^M (VJ, M written on it).
// ---------------------------------------------------------------------------
namespace {
json one_diode_circuit(const json& diodeDoc) {
    return {{"name", "d1"},
            {"ports", json::array({{{"name", "a"}}, {{"name", "k"}}})},
            {"components", json::array({{{"name", "D1"}, {"data", diodeDoc}}})},
            {"connections", json::array({pin_port_net("na", "D1", "anode", "a"),
                                         pin_port_net("nk", "D1", "cathode", "k")})}};
}
// The .model card's parameter `key` (e.g. "CJO") as a number; throws if absent.
double card_param(const std::string& net, const std::string& key) {
    const auto at = net.find(" " + key + "=");
    if (at == std::string::npos) throw std::runtime_error("no " + key + " in: " + net);
    return std::stod(net.substr(at + key.size() + 2));
}
double cj_at_reverse_bias(const std::string& net, double vr) {
    return card_param(net, "CJO") / std::pow(1.0 + vr / card_param(net, "VJ"), card_param(net, "M"));
}
} // namespace

TEST_CASE("diode design-requirement junction capacitance holds at its stated reverse bias", "[cias][cj]") {
    json diode = {{"semiconductor", {{"diode", json::object()}}},
                  {"inputs", {{"designRequirements", {{"deviceType", "diode"},
                                                      {"junctionCapacitance", 100e-12},
                                                      {"junctionCapacitanceVr", 10.0}}}}}};
    const std::string net = emit(one_diode_circuit(diode));
    // Ideal forward characteristic (no electrical block) and the requirement's capacitance.
    CHECK_THAT(net, ContainsSubstring(".model D_D1 D(IS=1e-14 N=1 RS=1e-6 CJO="));
    CHECK(std::abs(cj_at_reverse_bias(net, 10.0) / 100e-12 - 1.0) < 1e-8);
    CHECK(std::abs(card_param(net, "CJO") / (100e-12 * std::sqrt(11.0)) - 1.0) < 1e-8);
    // Zero bias is the CJO itself, i.e. NOT the stated 100 pF.
    CHECK(card_param(net, "CJO") > 300e-12);
}

TEST_CASE("datasheet junction capacitance honours junctionCapacitanceVr and wins over the requirement",
          "[cias][cj]") {
    json diode = {{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", {{"forwardVoltage", 1.0},
                                                         {"forwardVoltageAt", 8.0},
                                                         {"junctionCapacitance", 70e-12},
                                                         {"junctionCapacitanceVr", 4.0}}}}}}}}}}},
                  {"inputs", {{"designRequirements", {{"deviceType", "diode"},
                                                      {"junctionCapacitance", 100e-12},
                                                      {"junctionCapacitanceVr", 10.0}}}}}};
    const std::string net = emit(one_diode_circuit(diode));
    CHECK(std::abs(cj_at_reverse_bias(net, 4.0) / 70e-12 - 1.0) < 1e-8);
}

TEST_CASE("datasheet junction capacitance without a stated bias is the zero-bias CJO", "[cias][cj]") {
    json diode = {{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", {{"forwardVoltage", 1.0},
                                                         {"forwardVoltageAt", 1.0},
                                                         {"junctionCapacitance", 50e-12}}}}}}}}}}}};
    const std::string net = emit(one_diode_circuit(diode));
    CHECK(std::abs(card_param(net, "CJO") / 50e-12 - 1.0) < 1e-8);
}

TEST_CASE("datasheet junction capacitance is a dimensionWithTolerance, resolved by the PEAS resolver", "[cias][cj]") {
    // SAS diode.json electrical.junctionCapacitance: typical in nominal, a MAX-only value as {"maximum": x}.
    auto diode = [](json cj) {
        return json{{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", {{"forwardVoltage", 1.0},
                                                         {"forwardVoltageAt", 8.0},
                                                         {"junctionCapacitance", cj},
                                                         {"junctionCapacitanceVr", 4.0}}}}}}}}}}}};
    };
    for (const auto& [cj, want] : std::vector<std::pair<json, double>>{
             {json{{"nominal", 70e-12}}, 70e-12},
             {json{{"maximum", 90e-12}}, 90e-12},
             {json{{"minimum", 50e-12}, {"nominal", 70e-12}, {"maximum", 90e-12}}, 70e-12}}) {
        INFO(cj.dump());
        CHECK(std::abs(cj_at_reverse_bias(emit(one_diode_circuit(diode(cj))), 4.0) / want - 1.0) < 1e-8);
    }
    // An object with no bound, or a non-positive resolved value, is refused.
    CHECK_THROWS(emit(one_diode_circuit(diode(json::object()))));
    CHECK_THROWS(emit(one_diode_circuit(diode(json{{"nominal", -5e-12}}))));
}

TEST_CASE("no stated junction capacitance emits no CJO", "[cias][cj]") {
    json diode = {{"semiconductor", {{"diode", json::object()}}},
                  {"inputs", {{"designRequirements", {{"deviceType", "diode"}}}}}};
    const std::string net = emit(one_diode_circuit(diode));
    CHECK_THAT(net, ContainsSubstring(".model D_D1 D(IS=1e-14 N=1 RS=1e-6)"));
}

TEST_CASE("malformed junction capacitance throws", "[cias][cj]") {
    auto req = [](json dr) {
        dr["deviceType"] = "diode";
        return json{{"semiconductor", {{"diode", json::object()}}},
                    {"inputs", {{"designRequirements", dr}}}};
    };
    // A requirement C_j must state its bias (SAS dependentRequired).
    CHECK_THROWS_WITH(emit(one_diode_circuit(req({{"junctionCapacitance", 100e-12}}))),
                      ContainsSubstring("junctionCapacitanceVr"));
    CHECK_THROWS(emit(one_diode_circuit(req({{"junctionCapacitance", 0.0}, {"junctionCapacitanceVr", 10.0}}))));
    CHECK_THROWS(emit(one_diode_circuit(req({{"junctionCapacitance", "100p"}, {"junctionCapacitanceVr", 10.0}}))));
    CHECK_THROWS(emit(one_diode_circuit(req({{"junctionCapacitance", 1e-10}, {"junctionCapacitanceVr", -1.0}}))));
    json ds = {{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                  {"datasheetInfo", {{"electrical", {{"forwardVoltage", 1.0},
                                                     {"junctionCapacitance", -5e-12}}}}}}}}}}}};
    CHECK_THROWS(emit(one_diode_circuit(ds)));
}

// ═══ ABT #2705: model-less BJT (Q card + Gummel-Poon .model from the record) ═══════════════════════
namespace {
json one_bjt_circuit(const json& bjtDoc) {
    return {{"name", "q1"},
            {"ports", json::array({{{"name", "c"}}, {{"name", "b"}}, {{"name", "e"}}})},
            {"components", json::array({{{"name", "Q1"}, {"data", bjtDoc}}})},
            {"connections", json::array({pin_port_net("nc", "Q1", "collector", "c"),
                                         pin_port_net("nb", "Q1", "base", "b"),
                                         pin_port_net("ne", "Q1", "emitter", "e")})}};
}
// The atom SAS's bjt leaf builds for Central's CMPT3904 (TAS/data/bjts.ndjson, part + electrical verbatim).
json cmpt3904_atom() {
    return json::parse(R"JSON({"semiconductor": {"bjt": {"manufacturerInfo": {"name": "Central Semiconductor",
        "datasheetInfo": {"part": {"partNumber": "CMPT3904", "case": "SOT-23 (TO-236AB)", "package": "SOT-23 (TO-236AB)",
            "subType": "npn", "technology": "Si"},
          "electrical": {"collectorCurrent": 0.2, "powerDissipation": 0.35, "collectorEmitterVoltage": 40.0,
            "dcCurrentGain": {"minimum": 100.0, "maximum": 350.0}, "saturationVoltage": 0.2,
            "transitionFrequency": 300000000.0, "saturationVoltageIc": 0.01, "dcCurrentGainIc": 0.01}}}}},
        "inputs": {"designRequirements": {"deviceType": "bjt"}}})JSON");
}
const double kIdealIs = 1.0 * std::exp(-0.8334 / 0.025852);   // SAS's ideal diode junction (MKF DIDEAL)
} // namespace

TEST_CASE("model-less BJT CMPT3904: Q card + NPN card with IS, BF, RC, TF from the record", "[cias][bjt][abt2705]") {
    const std::string net = emit(one_bjt_circuit(cmpt3904_atom()));
    CHECK_THAT(net, ContainsSubstring("QQ1 c b e Q_Q1\n"));
    CHECK_THAT(net, ContainsSubstring(".model Q_Q1 NPN("));
    const auto is = net.find("NPN(IS=");
    REQUIRE(is != std::string::npos);
    CHECK(std::abs(std::stod(net.substr(is + 7)) / kIdealIs - 1.0) < 1e-8);
    CHECK(card_param(net, "BF") == 225.0);                                       // (100 + 350) / 2
    CHECK(std::abs(card_param(net, "RC") - 20.0) < 1e-9);                        // 0.2 V / 10 mA
    CHECK(std::abs(card_param(net, "TF") / (1.0 / (2 * M_PI * 3e8)) - 1.0) < 1e-8);
}

TEST_CASE("model-less BJT states only what the record states", "[cias][bjt][abt2705]") {
    json a = cmpt3904_atom();
    auto& el = a["semiconductor"]["bjt"]["manufacturerInfo"]["datasheetInfo"]["electrical"];
    el.erase("transitionFrequency");
    el.erase("saturationVoltageIc");   // Vce(sat) without its Ic: no RC
    const std::string net = emit(one_bjt_circuit(a));
    CHECK_THAT(net, !ContainsSubstring(" RC="));
    CHECK_THAT(net, !ContainsSubstring(" TF="));
    a["semiconductor"]["bjt"]["manufacturerInfo"]["datasheetInfo"]["part"]["subType"] = "pnp";
    CHECK_THAT(emit(one_bjt_circuit(a)), ContainsSubstring(".model Q_Q1 PNP("));
}

TEST_CASE("model-less BJT without polarity or h_FE throws; a seed needs both requirements", "[cias][bjt][abt2705]") {
    json noGain = cmpt3904_atom();
    noGain["semiconductor"]["bjt"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase("dcCurrentGain");
    CHECK_THROWS_WITH(emit(one_bjt_circuit(noGain)), ContainsSubstring("dcCurrentGain"));
    json noPol = cmpt3904_atom();
    noPol["semiconductor"]["bjt"]["manufacturerInfo"]["datasheetInfo"]["part"].erase("subType");
    CHECK_THROWS_WITH(emit(one_bjt_circuit(noPol)), ContainsSubstring("subType"));

    json seed = {{"semiconductor", {{"bjt", json::object()}}},
                 {"inputs", {{"designRequirements", {{"deviceType", "bjt"}, {"polarity", "npn"},
                                                     {"minimumDcCurrentGain", 80}}}}}};
    const std::string net = emit(one_bjt_circuit(seed));
    CHECK_THAT(net, ContainsSubstring(".model Q_Q1 NPN("));
    CHECK(card_param(net, "BF") == 80.0);
    CHECK_THAT(net, !ContainsSubstring(" RC="));
    json seedNoPol = seed; seedNoPol["inputs"]["designRequirements"].erase("polarity");
    CHECK_THROWS_WITH(emit(one_bjt_circuit(seedNoPol)), ContainsSubstring("polarity"));
    json seedNoGain = seed; seedNoGain["inputs"]["designRequirements"].erase("minimumDcCurrentGain");
    CHECK_THROWS_WITH(emit(one_bjt_circuit(seedNoGain)), ContainsSubstring("minimumDcCurrentGain"));
}

// ─────────────────────────────────────────────────────────────────────────────
// WP0 A (ABT #3021): the PEAS piecewiseLinearCharge nature, and typed refusals. Every assertion
// below is on the reason enum (and the field it names), never on message text.
// ─────────────────────────────────────────────────────────────────────────────

namespace {

json pwl_charge_circuit(json points) {
    json beh = {{"behavioral", {{"nature", "piecewiseLinearCharge"}, {"points", points}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    return {{"name", "coss"},
            {"ports", json::array({{{"name", "d"}}, {{"name", "s"}}})},
            {"components", json::array({{{"name", "Coss"}, {"data", beh}}})},
            {"connections", json::array({pin_port_net("nd", "Coss", "1", "d"),
                                         pin_port_net("ns", "Coss", "2", "s")})}};
}

// Breakpoints of a 3-segment Q(v): C = 1 nF on [-1, 0], 1 nF on [0, 10] and 0.1 nF on [10, 400] V.
json pwl_points() {
    return json::array({{{"voltage", -1.0}, {"charge", -1e-9}},
                        {{"voltage", 0.0}, {"charge", 0.0}},
                        {{"voltage", 10.0}, {"charge", 1e-8}},
                        {{"voltage", 400.0}, {"charge", 4.9e-8}}});
}

// Non-aborting: a call that does not throw a CiasConversionError leaves an empty optional, which fails its
// own CHECK, and the test case goes on, so every refusal is checked on its own.
template <class F>
std::optional<CIAS::CiasConversionError> catch_error(F&& f) {
    try {
        f();
    } catch (const CIAS::CiasConversionError& e) {
        return e;
    } catch (const std::exception&) {
        return std::nullopt;   // an untyped refusal fails the CHECK on the reason, not the whole test case
    }
    return std::nullopt;
}
std::optional<CIAS::CiasConversionReason> reason_of(const std::optional<CIAS::CiasConversionError>& e) {
    if (!e) return std::nullopt;
    return e->reason();
}
std::optional<std::string> field_of(const std::optional<CIAS::CiasConversionError>& e) {
    if (!e) return std::nullopt;
    return e->field();
}

} // namespace

TEST_CASE("piecewiseLinearCharge: ngspice charge on an implicit aux capacitor in Norton form, LTspice Q=table(x)",
          "[cias][pwlcharge]") {
    const json c = pwl_charge_circuit(pwl_points());
    const std::string ng = emit(c);
    // No series sense source on the port (decision 2026-12-08).
    CHECK(ng.find("Vsense_Coss") == std::string::npos);
    CHECK(ng.find("d__Coss") == std::string::npos);
    // The measured table, unchanged, feeds a Norton source (2/tau)*(Q(v) - q0) = (S/R0)*(Q(v) - q0) into
    // q__Coss with Rb = R0 to ground (open-circuit V(q__Coss) = S*(Q(v) - q0)); the charge sits on a real
    // capacitor Cq = 1/S (an implicit state) returned to ground through Rqs = R0, and G mirrors V(qc__Coss)/R0
    // from terminal 1 to terminal 2. S = 1/C_max: the segments are 1 nF, 1 nF and 0.1 nF, so C_max = 1e-9 F,
    // S = 1e9 V/C; tau = 1e-14 s, R0 = tau*S/2 = 5e-6 ohm, S/R0 = 2e14, 1/R0 = 200000; q0 = Q(0) = 0. No ddt():
    // ngspice's ddt() is an explicit lagged finite difference with a zero Jacobian (ABT #3481).
    CHECK_THAT(ng, ContainsSubstring(
        "BCoss 0 q__Coss I=2e+14*(pwl(V(d,s), -1,-1e-09, 0,0, 10,1e-08, 400,4.9e-08)-(0))\n"
        "Rb_Coss q__Coss 0 5e-06\n"
        "Cq_Coss q__Coss qc__Coss 1e-09\n"
        "Rqs_Coss qc__Coss 0 5e-06\n"
        "GCoss d s qc__Coss 0 200000\n"));
    CHECK(ng.find("ddt(") == std::string::npos);
    // The range the atom is defined on is stated in the deck (a simulator cannot refuse outside it).
    CHECK_THAT(ng, ContainsSubstring("in [-1, 400] V"));
    const std::string lt = emit(c, CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(lt, ContainsSubstring("CCoss d s Q=table(x, -1,-1e-09, 0,0, 10,1e-08, 400,4.9e-08)"));
    CHECK_THAT(lt, ContainsSubstring("in [-1, 400] V"));
}

TEST_CASE("piecewiseLinearCharge: no voltage-source branch carries the charge current", "[cias][pwlcharge]") {
    // Root cause of the 2026-12-09 aborts (cuk, cllc): a branch current of a V, E or B V= source (or the
    // controlling source of an F/H) is a Newton-checked unknown with abstol 1e-9 A. A capacitor current C*dv/h
    // flowing through one moves by (C/h)*dv between Newton iterations, which grows as 1/h near a switching edge,
    // and the timestep spirals to "timestep too small". The element must therefore put no capacitor current
    // on a branch-current unknown: its ngspice emission has no V/E/F/H element and no B with V=.
    const std::string ng = emit(pwl_charge_circuit(pwl_points()));
    std::istringstream in(ng);
    std::string line;
    int elementLines = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '*' || line[0] == '.') continue;
        if (line.find("Coss") == std::string::npos) continue;   // only this element's own lines
        ++elementLines;
        const char k = static_cast<char>(std::toupper(static_cast<unsigned char>(line[0])));
        INFO(line);
        CHECK(k != 'V');
        CHECK(k != 'E');
        CHECK(k != 'F');
        CHECK(k != 'H');
        if (k == 'B') CHECK(line.find(" V=") == std::string::npos);
    }
    CHECK(elementLines == 5);   // B, Rb, Cq, Rqs, G
}

TEST_CASE("piecewiseLinearCharge: the charge reference is Q(0) inside the table, else the first charge; "
          "a table with no capacitance is refused", "[cias][pwlcharge]") {
    // 0 V inside a segment: q0 interpolates the table, Q(0) = -2e-9 + (6e-9 - -2e-9) * (0 - -2)/(2 - -2) = 2e-9.
    json mid = json::array({{{"voltage", -2.0}, {"charge", -2e-9}},
                            {{"voltage", 2.0}, {"charge", 6e-9}},
                            {{"voltage", 400.0}, {"charge", 4.9e-8}}});
    CHECK_THAT(emit(pwl_charge_circuit(mid)), ContainsSubstring("400,4.9e-08)-(2e-09))\n"));
    // 0 V outside the table: q0 = the first charge.
    json pos = json::array({{{"voltage", 1.0}, {"charge", 3e-9}}, {{"voltage", 5.0}, {"charge", 7e-9}}});
    const std::string ng = emit(pwl_charge_circuit(pos));
    CHECK_THAT(ng, ContainsSubstring("BCoss 0 q__Coss I=2e+14*(pwl(V(d,s), 1,3e-09, 5,7e-09)-(3e-09))\n"));
    CHECK_THAT(ng, ContainsSubstring("Cq_Coss q__Coss qc__Coss 1e-09\n"));
    // A charge that never changes has no scale (C = 0 everywhere): a typed refusal, not a guessed capacitor.
    json flatQ = json::array({{{"voltage", 0.0}, {"charge", 1e-9}}, {{"voltage", 10.0}, {"charge", 1e-9}}});
    auto e = catch_error([&] { emit(pwl_charge_circuit(flatQ)); });
    CHECK(reason_of(e) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e) == "behavioral.points");
    // LTspice keeps its native Q=table() and needs no scale, so the same table is emitted there.
    CHECK_THAT(emit(pwl_charge_circuit(flatQ), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("CCoss d s Q=table(x, 0,1e-09, 10,1e-09)"));
}

TEST_CASE("piecewiseLinearCharge: voltages must ascend strictly, charges must not decrease", "[cias][pwlcharge]") {
    json flat = pwl_points();
    flat[2]["voltage"] = 0.0;   // repeats the previous voltage
    auto e1 = catch_error([&] { emit(pwl_charge_circuit(flat)); });
    CHECK(reason_of(e1) == CIAS::CiasConversionReason::BreakpointsNotMonotonic);
    CHECK(field_of(e1) == "behavioral.points[2].voltage");

    json negC = pwl_points();
    negC[3]["charge"] = 0.5e-8;  // below the 1e-8 C of the point before: a negative capacitance
    auto e2 = catch_error([&] { emit(pwl_charge_circuit(negC)); });
    CHECK(reason_of(e2) == CIAS::CiasConversionReason::BreakpointsNotMonotonic);
    CHECK(field_of(e2) == "behavioral.points[3].charge");

    auto e3 = catch_error([&] { emit(pwl_charge_circuit(json::array({{{"voltage", 0.0}, {"charge", 0.0}}}))); });
    CHECK(reason_of(e3) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e3) == "behavioral.points");

    json noPts = pwl_charge_circuit(pwl_points());
    noPts["components"][0]["data"]["behavioral"].erase("points");
    auto e4 = catch_error([&] { emit(noPts); });
    CHECK(reason_of(e4) == CIAS::CiasConversionReason::MissingField);
}

// ─────────────────────────────────────────────────────────────────────────────
// Continuous Coss (Alf, 2026-12-08 evening and 2026-12-10): the PEAS piecewiseLinearCapacitance nature.
// C(v) linear between breakpoints; ngspice: the Norton realisation of piecewiseLinearCharge with the closed-form
// quadratic Q(v) as two exact pwl() tables, v*pwl(v; C/2) + pwl(v; Q - v*C/2), an extra point beyond each end so C
// holds at the end values; LTspice: C ... Q=<the uramp sum in x>.
// Every refusal asserted on its reason enum and field.
// ─────────────────────────────────────────────────────────────────────────────

namespace {

json pwl_cap_circuit(json points) {
    json beh = {{"behavioral", {{"nature", "piecewiseLinearCapacitance"}, {"points", points}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    return {{"name", "coss"},
            {"ports", json::array({{{"name", "d"}}, {{"name", "s"}}})},
            {"components", json::array({{{"name", "Coss"}, {"data", beh}}})},
            {"connections", json::array({pin_port_net("nd", "Coss", "1", "d"),
                                         pin_port_net("ns", "Coss", "2", "s")})}};
}

// C = 4 nF at 0 V falling linearly to 2 nF at 10 V, then 2 nF flat to 20 V.
json pwl_cap_points() {
    return json::array({{{"voltage", 0.0}, {"capacitance", 4e-9}},
                        {{"voltage", 10.0}, {"capacitance", 2e-9}},
                        {{"voltage", 20.0}, {"capacitance", 2e-9}}});
}

// The Q(v) expression of the LTspice card 'CCoss d s Q=<expr>' read back as numbers:
// expr = a*(x-(v1)) + sum_j (c_j)*uramp(x-(d_j))*uramp(x-(d_j)). Throws if the text has another shape.
struct ChargeSum {
    double a = 0.0, v1 = 0.0;
    std::vector<std::pair<double, double>> terms;   // (c_j, d_j)
    double q(double v) const {
        double s = a * (v - v1);
        for (const auto& [c, d] : terms) { const double u = std::max(v - d, 0.0); s += c * u * u; }
        return s;
    }
    double cap(double v) const {   // dQ/dv, analytic
        double s = a;
        for (const auto& [c, d] : terms) s += 2.0 * c * std::max(v - d, 0.0);
        return s;
    }
};
ChargeSum parse_ltspice_charge(const std::string& deck) {
    const std::string key = "CCoss d s Q=";
    const size_t at = deck.find(key);
    if (at == std::string::npos) throw std::runtime_error("no LTspice Coss card");
    const std::string e = deck.substr(at + key.size(), deck.find('\n', at) - at - key.size());
    static const std::regex head(R"(^([^*]+)\*\(x-\(([^)]+)\)\))");
    static const std::regex term(R"(^\+\(([^)]+)\)\*uramp\(x-\(([^)]+)\)\)\*uramp\(x-\(([^)]+)\)\))");
    std::smatch m;
    ChargeSum out;
    if (!std::regex_search(e, m, head)) throw std::runtime_error("unexpected head: " + e);
    out.a = std::stod(m[1]);
    out.v1 = std::stod(m[2]);
    std::string rest = m.suffix();
    while (!rest.empty()) {
        if (!std::regex_search(rest, m, term) || m[2] != m[3]) throw std::runtime_error("unexpected term: " + rest);
        out.terms.emplace_back(std::stod(m[1]), std::stod(m[2]));
        rest = m.suffix();
    }
    return out;
}

// IPW60R024CFD7 Coss as SAS (8063c83, PIECEWISE_LINEAR_CAPACITANCE) lowers it from the TAS record: the measured
// cossVsVds points unchanged, plus (v_min, C_first) below the curve (v_min = -(Vf + Rd*I_S) = -1.203751078 V).
const std::vector<std::pair<double, double>> kIpwCoss = {
    {-1.203751078, 1.216e-07}, {0.105, 1.216e-07}, {2.98, 7.942e-08}, {6.204, 5.368e-08}, {9.519, 3.878e-08},
    {12.89, 3.011e-08}, {16.4, 2.496e-08}, {21.83, 2.101e-08}, {22.15, 3.01e-09}, {27.33, 1.603e-09},
    {33.0, 9.271e-10}, {35.89, 7.35e-10}, {39.57, 5.76e-10}, {44.23, 4.549e-10}, {49.95, 3.71e-10},
    {56.66, 3.164e-10}, {64.22, 2.807e-10}, {72.51, 2.559e-10}, {89.79, 2.25e-10}, {110.0, 2.056e-10},
    {131.8, 1.915e-10}, {167.0, 1.76e-10}, {204.9, 1.642e-10}, {245.2, 1.553e-10}, {287.4, 1.489e-10},
    {331.0, 1.446e-10}, {375.5, 1.422e-10}, {420.5, 1.413e-10}};

} // namespace

TEST_CASE("piecewiseLinearCapacitance: ngspice Norton realisation with Q(v) as two exact pwl tables, LTspice Q=<uramp expr in x>",
          "[cias][plcap]") {
    const json c = pwl_cap_circuit(pwl_cap_points());
    const std::string ng = emit(c);
    // ngspice: Q(v) = v*pwl(v; C/2) + pwl(v; Q - v*C/2), one extra point beyond each end (span 20 V) holding C.
    // Worked by hand from C = 4 nF at 0 V, 2 nF at 10 V and 20 V: Q(-20) = -4e-9*20 = -8e-8, Q(0) = 0,
    // Q(10) = (4+2)/2 nF*10 = 3e-8, Q(20) = 3e-8 + 2e-9*10 = 5e-8, Q(40) = 5e-8 + 2e-9*20 = 9e-8, so
    // R = Q - v*C/2 is -4e-8, 0, 2e-8, 3e-8, 5e-8 at v = -20, 0, 10, 20, 40; computed in double the last three
    // come out one unit in the last place high (2.0000000000000004e-08, ...), written round-trip exact. C_max = 4 nF:
    // S = 2.5e8 V/C, R0 = tau*S/2 = 1.25e-6 ohm, S/R0 = 2e14, 1/R0 = 800000, Cq = 4 nF. q0 = Q(0) = 0.
    const std::string q = "(V(d,s)*pwl(V(d,s), -20,2e-09, 0,2e-09, 10,1e-09, 20,1e-09, 40,1e-09)"
                          "+pwl(V(d,s), -20,-4e-08, 0,0, 10,2.0000000000000004e-08, 20,3.0000000000000004e-08, "
                          "40,5.000000000000001e-08))";
    CHECK_THAT(ng, ContainsSubstring(
        "BCoss 0 q__Coss I=2e+14*(" + q + "-(0))\n"
        "Rb_Coss q__Coss 0 1.25e-06\n"
        "Cq_Coss q__Coss qc__Coss 4e-09\n"
        "Rqs_Coss qc__Coss 0 1.25e-06\n"
        "GCoss d s qc__Coss 0 800000\n"));
    CHECK(ng.find("ddt(") == std::string::npos);
    CHECK(ng.find("uramp(") == std::string::npos);
    // The range and what the expression does outside it are stated in the deck.
    CHECK_THAT(ng, ContainsSubstring("in [0, 20] V; outside it the expression holds C at the end value "
                                     "(4e-09 F below, 2e-09 F above)"));
    // LTspice keeps the uramp sum: Q(v) = C_1*(v - v_1) + sum_k (s_k - s_{k-1})/2 * uramp(v - v_k)^2, s = -2e-10 F/V
    // on [0, 10], 0 on [10, 20] and 0 outside, so the coefficients are -1e-10 at 0 V, +1e-10 at 10 V, none at 20 V.
    const std::string lt = emit(c, CIAS::CircuitSimulator::Ltspice);
    CHECK_THAT(lt, ContainsSubstring("CCoss d s Q=4e-09*(x-(0))+(-1e-10)*uramp(x-(0))*uramp(x-(0))"
                                     "+(1e-10)*uramp(x-(10))*uramp(x-(10))\n"));
    CHECK_THAT(lt, ContainsSubstring("in [0, 20] V"));
}

TEST_CASE("piecewiseLinearCapacitance: no voltage-source branch carries the charge current", "[cias][plcap]") {
    // Same root cause as for piecewiseLinearCharge (2026-12-09 aborts): no V/E/F/H element, no B with V=.
    const std::string ng = emit(pwl_cap_circuit(pwl_cap_points()));
    std::istringstream in(ng);
    std::string line;
    int elementLines = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '*' || line[0] == '.') continue;
        if (line.find("Coss") == std::string::npos) continue;
        ++elementLines;
        const char k = static_cast<char>(std::toupper(static_cast<unsigned char>(line[0])));
        INFO(line);
        CHECK(k != 'V');
        CHECK(k != 'E');
        CHECK(k != 'F');
        CHECK(k != 'H');
        if (k == 'B') CHECK(line.find(" V=") == std::string::npos);
    }
    CHECK(elementLines == 5);   // B, Rb, Cq, Rqs, G
}

TEST_CASE("piecewiseLinearCapacitance: the emitted Q(v) passes through every measured C and the trapezoid charge "
          "(IPW60R024CFD7), and holds C at the end values outside the range", "[cias][plcap]") {
    json pts = json::array();
    for (const auto& [v, cap] : kIpwCoss) pts.push_back({{"voltage", v}, {"capacitance", cap}});
    const ChargeSum s = parse_ltspice_charge(emit(pwl_cap_circuit(pts), CIAS::CircuitSimulator::Ltspice));
    // At every breakpoint: C = the measured C (the expression's own dQ/dv), Q = the trapezoid of the measured C.
    // The sum cancels (its largest C term at 420.5 V is ~1.6e5 times the C there), so this also guards the
    // round-trip precision of the written coefficients: at 10 significant digits C is off by ~1e-5 relative.
    double trap = 0.0, worstC = 0.0, worstQ = 0.0;
    double qSpan = 0.0;
    for (size_t k = 1; k < kIpwCoss.size(); ++k)
        qSpan += (kIpwCoss[k].second + kIpwCoss[k - 1].second) / 2.0 * (kIpwCoss[k].first - kIpwCoss[k - 1].first);
    for (size_t k = 0; k < kIpwCoss.size(); ++k) {
        const auto& [v, cap] = kIpwCoss[k];
        if (k > 0) trap += (cap + kIpwCoss[k - 1].second) / 2.0 * (v - kIpwCoss[k - 1].first);
        worstC = std::max(worstC, std::abs(s.cap(v) / cap - 1.0));
        worstQ = std::max(worstQ, std::abs(s.q(v) - trap) / qSpan);
    }
    INFO("max |C/C_meas - 1| = " << worstC << ", max |Q - trapezoid| / Q span = " << worstQ);
    CHECK(worstC < 1e-9);
    CHECK(worstQ < 1e-10);   // double rounding of the cancelling sum is ~1e-12 of the span
    // Linear between breakpoints: at the middle of the 0.32 V cliff segment C is the mean of its ends.
    CHECK(std::abs(s.cap((21.83 + 22.15) / 2.0) / ((2.101e-08 + 3.01e-09) / 2.0) - 1.0) < 1e-9);
    // Outside the range (outside the model): C held at C_first below and at C_last above (D4).
    CHECK(std::abs(s.cap(-5.0) / 1.216e-07 - 1.0) < 1e-12);
    CHECK(std::abs(s.cap(600.0) / 1.413e-10 - 1.0) < 1e-6);
}

// The ngspice card 'BCoss 0 q__Coss I=S*((V(d,s)*pwl(V(d,s), v,c/2, ...)+pwl(V(d,s), v,r, ...))-(q0))' read back as
// the two tables. ngspice's pwl() extrapolates beyond the end points with the slope of the end segment (the emitter
// relies on it: the extra point on each side makes both tables continue so that C is held).
struct TwoTables {
    std::vector<std::pair<double, double>> half, rest;
    static double eval(const std::vector<std::pair<double, double>>& t, double v) {
        size_t k = 1;
        while (k + 1 < t.size() && v > t[k].first) ++k;
        const auto& [va, ya] = t[k - 1];
        const auto& [vb, yb] = t[k];
        return ya + (yb - ya) / (vb - va) * (v - va);
    }
    static double slope(const std::vector<std::pair<double, double>>& t, double v, bool right) {
        size_t k = 1;
        while (k + 1 < t.size() && (right ? v >= t[k].first : v > t[k].first)) ++k;
        return (t[k].second - t[k - 1].second) / (t[k].first - t[k - 1].first);
    }
    double q(double v) const { return v * eval(half, v) + eval(rest, v); }
    // dQ/dv on the segment to the right (or left) of v, analytic: pwl1 + v*pwl1' + pwl2'.
    double cap(double v, bool right) const {
        return eval(half, v) + v * slope(half, v, right) + slope(rest, v, right);
    }
};
std::vector<std::pair<double, double>> parse_table(const std::string& text) {
    static const std::regex pair_re(R"(, ?([^,)]+),([^,)]+))");
    std::vector<std::pair<double, double>> out;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), pair_re); it != std::sregex_iterator(); ++it)
        out.emplace_back(std::stod((*it)[1]), std::stod((*it)[2]));
    return out;
}
TwoTables parse_ngspice_tables(const std::string& deck) {
    const std::string key = "BCoss 0 q__Coss I=";
    const size_t at = deck.find(key);
    if (at == std::string::npos) throw std::runtime_error("no ngspice Coss card");
    const std::string e = deck.substr(at + key.size(), deck.find('\n', at) - at - key.size());
    static const std::regex shape(R"(\(\(V\(d,s\)\*pwl\(V\(d,s\)((?:, ?[^,)]+,[^,)]+)+)\)\+pwl\(V\(d,s\)((?:, ?[^,)]+,[^,)]+)+)\)\)-)");
    std::smatch m;
    if (!std::regex_search(e, m, shape)) throw std::runtime_error("unexpected ngspice Coss text: " + e);
    return {parse_table(m[1]), parse_table(m[2])};
}

TEST_CASE("piecewiseLinearCapacitance: the ngspice two-table Q(v) passes through every measured C and the trapezoid "
          "charge (IPW60R024CFD7), is the linear-C quadratic between them, and holds C outside the range",
          "[cias][plcap]") {
    json pts = json::array();
    for (const auto& [v, cap] : kIpwCoss) pts.push_back({{"voltage", v}, {"capacitance", cap}});
    const TwoTables t = parse_ngspice_tables(emit(pwl_cap_circuit(pts)));
    // One extra point beyond each end: the 28 breakpoints plus two, in both tables.
    CHECK(t.half.size() == kIpwCoss.size() + 2);
    CHECK(t.rest.size() == kIpwCoss.size() + 2);
    // Expected values come from the datasheet points and the trapezoid only: C = the measured C at each breakpoint
    // (the slope of Q on both sides of it), Q = the running trapezoid sum of the measured C.
    double qSpan = 0.0;
    for (size_t k = 1; k < kIpwCoss.size(); ++k)
        qSpan += (kIpwCoss[k].second + kIpwCoss[k - 1].second) / 2.0 * (kIpwCoss[k].first - kIpwCoss[k - 1].first);
    double trap = 0.0, worstC = 0.0, worstQ = 0.0;
    for (size_t k = 0; k < kIpwCoss.size(); ++k) {
        const auto& [v, cap] = kIpwCoss[k];
        if (k > 0) trap += (cap + kIpwCoss[k - 1].second) / 2.0 * (v - kIpwCoss[k - 1].first);
        if (k > 0) worstC = std::max(worstC, std::abs(t.cap(v, false) / cap - 1.0));   // arriving from the left
        if (k + 1 < kIpwCoss.size()) worstC = std::max(worstC, std::abs(t.cap(v, true) / cap - 1.0));   // leaving
        worstQ = std::max(worstQ, std::abs(t.q(v) - trap) / qSpan);
    }
    INFO("max |C/C_meas - 1| = " << worstC << ", max |Q - trapezoid| / Q span = " << worstQ);
    CHECK(worstC < 1e-9);
    CHECK(worstQ < 1e-10);
    // Between breakpoints C is linear in v and Q is the trapezoid up to that v: at 1/4, 1/2 and 3/4 of every
    // segment, C = the linear interpolation of the measured C and Q = Q(left) + (C(left) + C(v))/2 * (v - left).
    double worstMidC = 0.0, worstMidQ = 0.0, qLeft = 0.0;
    for (size_t k = 1; k < kIpwCoss.size(); ++k) {
        const auto& [va, ca] = kIpwCoss[k - 1];
        const auto& [vb, cb] = kIpwCoss[k];
        for (double f : {0.25, 0.5, 0.75}) {
            const double v = va + f * (vb - va), cv = ca + f * (cb - ca);
            worstMidC = std::max(worstMidC, std::abs(t.cap(v, true) / cv - 1.0));
            worstMidQ = std::max(worstMidQ, std::abs(t.q(v) - (qLeft + (ca + cv) / 2.0 * (v - va))) / qSpan);
        }
        qLeft += (ca + cb) / 2.0 * (vb - va);
    }
    INFO("between breakpoints: max |C/C_lin - 1| = " << worstMidC << ", max |Q - trapezoid| / Q span = " << worstMidQ);
    CHECK(worstMidC < 1e-9);
    CHECK(worstMidQ < 1e-10);
    // The 0.32 V cliff segment: at its middle C is the mean of its ends.
    CHECK(std::abs(t.cap((21.83 + 22.15) / 2.0, true) / ((2.101e-08 + 3.01e-09) / 2.0) - 1.0) < 1e-9);
    // Outside the range (outside the model): C held at C_first below and C_last above, in the extra segment and
    // beyond it (extrapolation), with Q continuing as Q(end) + C_end * (v - v_end).
    const double vFirst = kIpwCoss.front().first, vLast = kIpwCoss.back().first;
    const double cFirst = kIpwCoss.front().second, cLast = kIpwCoss.back().second;
    for (double v : {-5.0, -400.0, -1000.0}) {
        CHECK(std::abs(t.cap(v, true) / cFirst - 1.0) < 1e-9);
        CHECK(std::abs(t.q(v) - (0.0 + cFirst * (v - vFirst))) / qSpan < 1e-10);
    }
    for (double v : {600.0, 800.0, 2000.0}) {
        CHECK(std::abs(t.cap(v, true) / cLast - 1.0) < 1e-6);
        CHECK(std::abs(t.q(v) - (qSpan + cLast * (v - vLast))) / qSpan < 1e-10);
    }
}

TEST_CASE("piecewiseLinearCapacitance: the charge reference is Q(0) inside the range, else 0 at the first point",
          "[cias][plcap]") {
    // 0 V inside the first segment: C = 1 nF at -2 V rising to 3 nF at 2 V (slope 0.5 nF/V):
    // Q(0) - Q(-2) = 1e-9*2 + 0.5e-9*2^2/2 = 3e-9 C.
    json mid = json::array({{{"voltage", -2.0}, {"capacitance", 1e-9}},
                            {{"voltage", 2.0}, {"capacitance", 3e-9}},
                            {{"voltage", 10.0}, {"capacitance", 3e-9}}});
    CHECK_THAT(emit(pwl_cap_circuit(mid)), ContainsSubstring(")-(3e-09))\n"));
    // 0 V below the range: q0 = Q(v_1) = 0. C_max = 7 nF -> Cq = 7 nF.
    json pos = json::array({{{"voltage", 1.0}, {"capacitance", 7e-9}}, {{"voltage", 5.0}, {"capacitance", 3e-9}}});
    const std::string ng = emit(pwl_cap_circuit(pos));
    CHECK_THAT(ng, ContainsSubstring(")-(0))\n"));
    CHECK_THAT(ng, ContainsSubstring("Cq_Coss q__Coss qc__Coss 7e-09\n"));
}

TEST_CASE("piecewiseLinearCapacitance: invalid atoms are refused with a reason enum", "[cias][plcap]") {
    json noPts = pwl_cap_circuit(pwl_cap_points());
    noPts["components"][0]["data"]["behavioral"].erase("points");
    auto e1 = catch_error([&] { emit(noPts); });
    CHECK(reason_of(e1) == CIAS::CiasConversionReason::MissingField);
    CHECK(field_of(e1) == "behavioral.points");

    auto e2 = catch_error([&] { emit(pwl_cap_circuit(json::array({{{"voltage", 0.0}, {"capacitance", 1e-9}}}))); });
    CHECK(reason_of(e2) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e2) == "behavioral.points");

    json zeroC = pwl_cap_points();
    zeroC[1]["capacitance"] = 0.0;
    auto e3 = catch_error([&] { emit(pwl_cap_circuit(zeroC)); });
    CHECK(reason_of(e3) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e3) == "behavioral.points[1].capacitance");

    json negC = pwl_cap_points();
    negC[2]["capacitance"] = -1e-9;
    auto e4 = catch_error([&] { emit(pwl_cap_circuit(negC), CIAS::CircuitSimulator::Ltspice); });
    CHECK(reason_of(e4) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e4) == "behavioral.points[2].capacitance");

    json repeated = pwl_cap_points();
    repeated[2]["voltage"] = 10.0;
    auto e5 = catch_error([&] { emit(pwl_cap_circuit(repeated)); });
    CHECK(reason_of(e5) == CIAS::CiasConversionReason::BreakpointsNotMonotonic);
    CHECK(field_of(e5) == "behavioral.points[2].voltage");

    json chargeKeys = json::array({{{"voltage", 0.0}, {"charge", 0.0}}, {{"voltage", 10.0}, {"charge", 1e-8}}});
    auto e6 = catch_error([&] { emit(pwl_cap_circuit(chargeKeys)); });
    CHECK(reason_of(e6) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e6) == "behavioral.points[0]");

    json str = pwl_cap_points();
    str[0]["capacitance"] = "4n";
    auto e7 = catch_error([&] { emit(pwl_cap_circuit(str)); });
    CHECK(reason_of(e7) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(e7) == "behavioral.points[0]");
}

// ─────────────────────────────────────────────────────────────────────────────
// S10: the PEAS piecewiseLinearDiode nature (Vf, Rd). One exact B-source text for both dialects;
// every refusal asserted on its reason enum and field.
// ─────────────────────────────────────────────────────────────────────────────

namespace {

json pwl_diode_behavioral(json offState) {
    return {{"nature", "piecewiseLinearDiode"}, {"thresholdVoltage", 0.72}, {"slopeResistance", 0.012},
            {"offState", offState}};
}

json pwl_diode_circuit(json behavioral) {
    json data = {{"behavioral", behavioral}, {"inputs", {{"designRequirements", json::object()}}}};
    return {{"name", "bodydiode"},
            {"ports", json::array({{{"name", "sw"}}, {{"name", "vin"}}})},
            {"components", json::array({{{"name", "Dbody"}, {"data", data}}})},
            {"connections", json::array({pin_port_net("sw", "Dbody", "anode", "sw"),
                                         pin_port_net("vin", "Dbody", "cathode", "vin")})}};
}

} // namespace

TEST_CASE("piecewiseLinearDiode: one exact B-source for ngspice and LTspice", "[cias][pwldiode]") {
    const json open = pwl_diode_circuit(pwl_diode_behavioral({{"kind", "open"}}));
    for (auto sim : {CIAS::CircuitSimulator::Ngspice, CIAS::CircuitSimulator::Ltspice}) {
        const std::string net = emit(open, sim);
        CHECK_THAT(net, ContainsSubstring("\nBDbody sw vin I=max(V(sw,vin)-0.72,0)/0.012\n"));
        CHECK_THAT(net, ContainsSubstring("* piecewiseLinearDiode Dbody: i = max(V(sw,vin)-0.72,0)/0.012; "
                                          "off state open; exact (no smoothing), no breakdown, no junction "
                                          "capacitance, no reverse recovery\n"));
        CHECK_THAT(net, !ContainsSubstring("*V(sw,vin)+"));   // 'open' adds no conductance
    }

    const json par = pwl_diode_circuit(pwl_diode_behavioral({{"kind", "parallelConductance"}, {"conductance", 1e-9}}));
    for (auto sim : {CIAS::CircuitSimulator::Ngspice, CIAS::CircuitSimulator::Ltspice}) {
        const std::string net = emit(par, sim);
        CHECK_THAT(net, ContainsSubstring("\nBDbody sw vin I=1e-09*V(sw,vin)+max(V(sw,vin)-0.72,0)/0.012\n"));
        CHECK_THAT(net, ContainsSubstring("* piecewiseLinearDiode Dbody: i = max(V(sw,vin)-0.72,0)/0.012 + "
                                          "1e-09*V(sw,vin); off state parallelConductance G=1e-09 S; exact "
                                          "(no smoothing), no breakdown, no junction capacitance, no reverse "
                                          "recovery\n"));
    }

    // Vf = 0 is legal (schema minimum 0).
    json zero = pwl_diode_behavioral({{"kind", "open"}});
    zero["thresholdVoltage"] = 0.0;
    CHECK_THAT(emit(pwl_diode_circuit(zero)), ContainsSubstring("\nBDbody sw vin I=max(V(sw,vin)-0,0)/0.012\n"));
}

TEST_CASE("piecewiseLinearDiode: invalid atoms are refused with a reason enum", "[cias][pwldiode]") {
    using R = CIAS::CiasConversionReason;
    struct Case { const char* what; json beh; R reason; const char* field; };
    auto with = [](const char* key, json value) {
        json b = pwl_diode_behavioral({{"kind", "open"}});
        if (value.is_null()) b.erase(key); else b[key] = value;
        return b;
    };
    const std::vector<Case> cases = {
        {"no thresholdVoltage", with("thresholdVoltage", nullptr), R::MissingField, "behavioral.thresholdVoltage"},
        {"no slopeResistance", with("slopeResistance", nullptr), R::MissingField, "behavioral.slopeResistance"},
        {"no offState", with("offState", nullptr), R::MissingField, "behavioral.offState"},
        {"Vf negative", with("thresholdVoltage", -0.1), R::InvalidValue, "behavioral.thresholdVoltage"},
        {"Vf a string", with("thresholdVoltage", "0.72"), R::InvalidValue, "behavioral.thresholdVoltage"},
        {"Rd zero", with("slopeResistance", 0.0), R::InvalidValue, "behavioral.slopeResistance"},
        {"Rd negative", with("slopeResistance", -0.012), R::InvalidValue, "behavioral.slopeResistance"},
        {"offState a string", with("offState", "open"), R::InvalidValue, "behavioral.offState.kind"},
        {"offState without kind", with("offState", {{"conductance", 1e-9}}), R::InvalidValue, "behavioral.offState.kind"},
        {"unknown offState kind", with("offState", {{"kind", "resistive"}}), R::UnknownDiscriminator, "behavioral.offState.kind"},
        {"parallelConductance without conductance", with("offState", {{"kind", "parallelConductance"}}),
         R::MissingField, "behavioral.offState.conductance"},
        {"parallelConductance zero", with("offState", {{"kind", "parallelConductance"}, {"conductance", 0.0}}),
         R::InvalidValue, "behavioral.offState.conductance"},
        {"parallelConductance negative", with("offState", {{"kind", "parallelConductance"}, {"conductance", -1e-9}}),
         R::InvalidValue, "behavioral.offState.conductance"},
    };
    for (const auto& k : cases) {
        INFO(k.what);
        auto e = catch_error([&] { emit(pwl_diode_circuit(k.beh)); });
        CHECK(reason_of(e) == k.reason);
        CHECK(field_of(e) == std::string(k.field));
    }

    // Pins are the semiconductor diode's own: 'anode'/'cathode', not '1'/'2'.
    json wrongPin = pwl_diode_circuit(pwl_diode_behavioral({{"kind", "open"}}));
    wrongPin["connections"][0]["endpoints"][0]["pin"] = "1";
    auto ep = catch_error([&] { emit(wrongPin); });
    CHECK(reason_of(ep) == R::UnknownPin);
    CHECK(field_of(ep) == "1");
}

TEST_CASE("emitter refusals carry a reason enum", "[cias][typed]") {
    json beh = pwl_charge_circuit(pwl_points());
    beh["components"][0]["data"]["behavioral"]["nature"] = "piecewiseLinearFlux";   // no such nature
    CHECK(reason_of(catch_error([&] { emit(beh); })) == CIAS::CiasConversionReason::UnknownNature);

    json pin = rc_circuit();
    pin["connections"][0]["endpoints"][0]["pin"] = "gat";
    auto ep = catch_error([&] { emit(pin); });
    CHECK(reason_of(ep) == CIAS::CiasConversionReason::UnknownPin);
    CHECK(field_of(ep) == "gat");

    json twoPorts = rc_circuit();
    twoPorts["connections"][0]["endpoints"].push_back({{"port", "gnd"}});
    CHECK(reason_of(catch_error([&] { emit(twoPorts); })) == CIAS::CiasConversionReason::NetAtTwoPorts);

    json uri = rc_circuit();
    uri["components"][0]["data"] = "tas://resistors/R123";
    CHECK(reason_of(catch_error([&] { emit(uri); })) == CIAS::CiasConversionReason::UnresolvedReference);

    json noDisc = rc_circuit();
    noDisc["components"][0]["data"] = {{"inputs", {{"designRequirements", json::object()}}}};
    CHECK(reason_of(catch_error([&] { emit(noDisc); })) == CIAS::CiasConversionReason::UnknownDiscriminator);

    json noR = rc_circuit();
    noR["components"][0]["data"] = {{"resistor", json::object()}};
    auto er = catch_error([&] { emit(noR); });
    CHECK(reason_of(er) == CIAS::CiasConversionReason::MissingField);
    CHECK(field_of(er) == "resistance");

    CHECK(reason_of(catch_error([&] { emit(rc_circuit(), CIAS::CircuitSimulator::Plecs); })) == CIAS::CiasConversionReason::UnsupportedSimulator);

    json badEp = rc_circuit();
    badEp["connections"][0]["endpoints"][0] = {{"component", "R1"}};   // neither a pin nor a port endpoint
    CHECK(reason_of(catch_error([&] { emit(badEp); })) == CIAS::CiasConversionReason::InvalidValue);
}

// ═══ Decision 10 (2026-12-08 evening): the forward card SAS fits to the curve, stated as modelParams {is, n, rs} ═══
TEST_CASE("diode modelParams {is, n, rs} is the forward card; C_j, TT and BV still from electrical",
          "[cias][diodecard]") {
    // The atom SAS builds for a fitted diode (values: a test input of the right magnitudes).
    auto atom = [](json mp) {
        return json{{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", {{"forwardVoltage", 1.5}, {"forwardVoltageAt", 10.0},
                                                         {"reverseVoltage", 1200.0},
                                                         {"junctionCapacitance", 50e-12},
                                                         // SAS shape since Alf ruling 218: dimensionWithTolerance
                                                         // (same value as the old bare 2e-8, typical -> nominal).
                                                         {"reverseRecoveryTime", {{"nominal", 2e-8}}}}},
                                         {"modelParams", mp}}}}}}}}}};
    };
    const std::string net = emit(one_diode_circuit(atom({{"is", 1.53e-9}, {"n", 1.988}, {"rs", 0.0371}})));
    CHECK_THAT(net, ContainsSubstring(".model D_D1 D(IS=1.53e-09 N=1.988 RS=0.0371 CJO="));
    CHECK_THAT(net, ContainsSubstring(" TT=2e-08 BV=1200)"));
    CHECK(std::abs(card_param(net, "CJO") / 50e-12 - 1.0) < 1e-8);
    // Without modelParams: the single-point card (IS from 1.5 V at 10 A, N = 1), as before.
    json noMp = atom(json::object());
    noMp["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"].erase("modelParams");
    CHECK_THAT(emit(one_diode_circuit(noMp)), ContainsSubstring(" N=1 RS=1e-6 CJO="));
    // Other stored modelParams keys alone (no is/n/rs) do not make a forward card.
    CHECK_THAT(emit(one_diode_circuit(atom({{"cj0", 1e-10}}))), ContainsSubstring(" N=1 RS=1e-6 CJO="));

    // is, n, rs come together, finite, is > 0, n > 0, rs >= 0.
    const auto partial = catch_error([&] { emit(one_diode_circuit(atom({{"is", 1e-9}, {"n", 1.5}}))); });
    CHECK(reason_of(partial) == CIAS::CiasConversionReason::MissingField);
    CHECK(field_of(partial) == std::optional<std::string>("manufacturerInfo.datasheetInfo.modelParams.rs"));
    CHECK(reason_of(catch_error([&] { emit(one_diode_circuit(atom({{"is", 0.0}, {"n", 1.5}, {"rs", 0.01}}))); }))
          == CIAS::CiasConversionReason::InvalidValue);
    CHECK(reason_of(catch_error([&] { emit(one_diode_circuit(atom({{"is", 1e-9}, {"n", 1.5}, {"rs", -0.01}}))); }))
          == CIAS::CiasConversionReason::InvalidValue);
    CHECK(reason_of(catch_error([&] { emit(one_diode_circuit(atom({{"is", "1e-9"}, {"n", 1.5}, {"rs", 0.01}}))); }))
          == CIAS::CiasConversionReason::InvalidValue);
    // With RS = 0 (a card on the RS >= 0 bound) the card is still emitted.
    CHECK_THAT(emit(one_diode_circuit(atom({{"is", 1e-9}, {"n", 1.5}, {"rs", 0.0}}))),
               ContainsSubstring("D(IS=1e-09 N=1.5 RS=0 CJO="));
}

// ═══ Ruling 25 (Alf 2026-12-10): the TVS breakdown card SAS states as modelParams {bv, ibv} ═══
TEST_CASE("diode modelParams {bv, ibv} is the breakdown card on every forward branch", "[cias][diodecard][tvs]") {
    // The atom SAS builds for a TVS (values: a test input of the right magnitudes).
    auto atom = [](json elec, json mp) {
        return json{{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", elec}, {"modelParams", mp}}}}}}}}}};
    };
    const json bvBlock = {{"breakdownVoltage", {{"minimum", 83.3}, {"maximum", 92.1}}}, {"standoffVoltage", 75.0}};
    const json card = {{"bv", 87.7}, {"ibv", 0.001}};
    // No forward point: the ideal forward law, now carrying the breakdown (this branch emitted no BV at all).
    CHECK_THAT(emit(one_diode_circuit(atom(bvBlock, card))),
               ContainsSubstring(".model D_D1 D(IS=1e-14 N=1 RS=1e-6 BV=87.7 IBV=0.001)"));
    // A stated forward point: the single-point card; modelParams' BV/IBV replace the BV read from electrical.
    json withVf = bvBlock;
    withVf["forwardVoltage"] = 3.5;
    withVf["forwardVoltageAt"] = 35.0;
    withVf["junctionCapacitance"] = 1e-10;
    const std::string net = emit(one_diode_circuit(atom(withVf, card)));
    CHECK_THAT(net, ContainsSubstring(" BV=87.7 IBV=0.001)"));
    CHECK(net.find(" BV=", net.find(" BV=") + 1) == std::string::npos);   // one BV on the card
    CHECK(std::abs(card_param(net, "CJO") / 1e-10 - 1.0) < 1e-8);
    // With a fitted forward card too.
    CHECK_THAT(emit(one_diode_circuit(atom(bvBlock, {{"is", 1e-9}, {"n", 1.5}, {"rs", 0.01}, {"bv", 87.7},
                                                     {"ibv", 0.001}}))),
               ContainsSubstring("D(IS=1e-09 N=1.5 RS=0.01 BV=87.7 IBV=0.001)"));
    // bv and ibv come together, positive and finite.
    const auto half = catch_error([&] { emit(one_diode_circuit(atom(bvBlock, {{"bv", 87.7}}))); });
    CHECK(reason_of(half) == CIAS::CiasConversionReason::MissingField);
    CHECK(field_of(half) == std::optional<std::string>("manufacturerInfo.datasheetInfo.modelParams.ibv"));
    CHECK(reason_of(catch_error([&] { emit(one_diode_circuit(atom(bvBlock, {{"bv", 87.7}, {"ibv", 0.0}}))); }))
          == CIAS::CiasConversionReason::InvalidValue);
    CHECK(reason_of(catch_error([&] { emit(one_diode_circuit(atom(bvBlock, {{"bv", "87.7"}, {"ibv", 1e-3}}))); }))
          == CIAS::CiasConversionReason::InvalidValue);
}

// A single-point card needs the current its forward voltage was measured at: no assumed 1 A stands in for it.
TEST_CASE("diode single-point card: forwardVoltage without forwardVoltageAt is refused (MissingField)",
          "[cias][diodecard]") {
    auto atom = [](json elec) {
        return json{{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", {{"electrical", elec}}}}}}}}}};
    };
    // Stated point: IS = 10 A * exp(-1.5 V / Vt), N = 1.
    CHECK_THAT(emit(one_diode_circuit(atom({{"forwardVoltage", 1.5}, {"forwardVoltageAt", 10.0}}))),
               ContainsSubstring(" N=1 RS=1e-6"));
    const auto missing = catch_error([&] { emit(one_diode_circuit(atom({{"forwardVoltage", 1.5}}))); });
    CHECK(reason_of(missing) == CIAS::CiasConversionReason::MissingField);
    CHECK(field_of(missing) == std::optional<std::string>("manufacturerInfo.datasheetInfo.electrical.forwardVoltageAt"));
    const auto unreadable = catch_error([&] {
        emit(one_diode_circuit(atom({{"forwardVoltage", 1.5}, {"forwardVoltageAt", json::object()}}))); });
    CHECK(reason_of(unreadable) == CIAS::CiasConversionReason::InvalidValue);
    CHECK(field_of(unreadable) == std::optional<std::string>("manufacturerInfo.datasheetInfo.electrical.forwardVoltageAt"));
}

// ─────────────────────────────────────────────────────────────────────────────
// Generic charge/flux natures on an implicit aux capacitor (follow-up of ABT #3481): ngspice's ddt() is an
// explicit, lagged finite difference with a zero Jacobian, so these natures hold their state on a real
// capacitor, in the Norton form of piecewiseLinearCharge (no voltage-source branch carries the capacitor's
// current). The scale S = 1/(the expression's largest slope over the record's behavioral.variableRange,
// PEAS-RFC 0008) and the reference f(0) come from evaluating the expression; no stated range is a typed refusal.
// ─────────────────────────────────────────────────────────────────────────────

namespace {
// The two-terminal brick; `range` = {minimum, maximum} of the record's variableRange, or none.
json behavioral_two_terminal(const std::string& nature, const std::string& expression,
                             std::optional<std::pair<double, double>> range = std::nullopt) {
    json beh = {{"behavioral", {{"nature", nature}, {"expression", expression}}},
                {"inputs", {{"designRequirements", json::object()}}}};
    if (range)
        beh["behavioral"]["variableRange"] = {{"minimum", range->first}, {"maximum", range->second}};
    return {{"name", "st"},
            {"ports", json::array({{{"name", "a"}}, {{"name", "b"}}})},
            {"components", json::array({{{"name", "X1"}, {"data", beh}}})},
            {"connections", json::array({pin_port_net("na", "X1", "1", "a"), pin_port_net("nb", "X1", "2", "b")})}};
}
std::string emit_x1(const std::string& nature, const std::string& expression, double lo, double hi) {
    return emit(behavioral_two_terminal(nature, expression, std::make_pair(lo, hi)));
}
// The value of element card `name`'s last field (e.g. the capacitance of "Cq_X1 q__X1 qc__X1 <C>").
double card_value(const std::string& net, const std::string& name) {
    const size_t at = net.find("\n" + name + " ");
    REQUIRE(at != std::string::npos);
    const size_t end = net.find('\n', at + 1);
    const std::string line = net.substr(at + 1, end - at - 1);
    return std::stod(line.substr(line.rfind(' ') + 1));
}
// True when a card of the deck is a voltage source, F, or H (a branch whose current is an MNA unknown).
bool has_v_f_h_card(const std::string& net) {
    std::istringstream in(net);
    std::string line;
    while (std::getline(in, line))
        if (!line.empty() && (line[0] == 'V' || line[0] == 'F' || line[0] == 'H')) return true;
    return false;
}
}  // namespace

TEST_CASE("charge behavioral: ngspice holds Q on an implicit aux capacitor in Norton form, LTspice keeps Q=",
          "[cias][natures]") {
    // A linear 2.2 nF charge: S = 1/C, so the aux node carries the terminal voltage exactly and Cq = C.
    // R0 = tau*S/2 = 1e-14*454545454.5/2 = 2.272727e-6 ohm, S/R0 = 2/tau = 2e14, 1/R0 = 440000.
    const std::string ng = emit_x1("charge", "2.2n*v", 0.0, 100.0);
    CHECK_THAT(ng, ContainsSubstring(
        "BX1 0 q__X1 I=2e+14*((2.2n*V(a,b))-(0))\n"
        "Rb_X1 q__X1 0 2.272727273e-06\n"
        "Cq_X1 q__X1 qc__X1 2.2e-09\n"
        "Rqs_X1 qc__X1 0 2.272727273e-06\n"
        "GX1 a b qc__X1 0 440000\n"));
    CHECK(ng.find("ddt(") == std::string::npos);
    // No voltage-source branch carries the capacitor current: no V, F or H card at all.
    CHECK_FALSE(has_v_f_h_card(ng));
    // The own current i of a charge is G's current, dQ/dt = V(qc__X1)/R0. 1n*v + 1e-12*i: every variable takes
    // the probe value, slope 1.001e-9 (found by the sampled search), S = 1/1.001e-9 V/C, 1/R0 = 2/(tau*S) = 200200.
    const std::string withI = emit_x1("charge", "1n*v+1e-12*i", -10.0, 10.0);
    CHECK_THAT(withI, ContainsSubstring("*((1n*V(a,b)+1e-12*(200200"));
    CHECK_THAT(withI, ContainsSubstring("*V(qc__X1)))-(0))"));
    CHECK(std::abs(card_value(withI, "Cq_X1") / 1.001e-9 - 1.0) < 1e-8);
    CHECK(std::abs(card_value(withI, "GX1") / 200200.0 - 1.0) < 1e-8);
    // The reference is Q(0), so a 'uic' start (aux nodes at 0 V) is consistent: 1n*v + 3n gives q0 = 3n.
    CHECK_THAT(emit_x1("charge", "1n*v+3n", 0.0, 10.0),
               ContainsSubstring("BX1 0 q__X1 I=2e+14*((1n*V(a,b)+3n)-(3e-09))\n"));
    // LTspice needs no range: its native Q= takes the expression as it is.
    CHECK_THAT(emit(behavioral_two_terminal("charge", "2.2n*v"), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("CX1 a b Q=2.2n*x"));
}

TEST_CASE("flux behavioral: Norton form with E carrying the inductor current, no V/F/H branch",
          "[cias][natures]") {
    // Linear 2 uH on [-5, 5] A: S = 500000 A/Wb, R0 = tau*S/2 = 2.5e-9, 1/R0 = 4e8.
    const std::string ng = emit_x1("flux", "2u*i", -5.0, 5.0);
    CHECK_THAT(ng, ContainsSubstring(
        "BX1 0 psi__X1 I=2e+14*((2u*I(EX1))-(0))\n"
        "Rb_X1 psi__X1 0 2.5e-09\n"
        "Cpsi_X1 psi__X1 psic__X1 2e-06\n"
        "Rpsis_X1 psic__X1 0 2.5e-09\n"
        "EX1 a b psic__X1 0 400000000\n"));
    CHECK_FALSE(has_v_f_h_card(ng));
}

TEST_CASE("flux/charge: S = 1 / the largest slope over the record's stated variableRange", "[cias][natures]") {
    // Psi(i) = 2 uWb*tanh(i/2) + 0.1 uH*i: L(i) = 1 uH/cosh^2(i/2) + 0.1 uH, largest at i = 0 (1.1 uH). The
    // range [-3, 10] A has 0 inside, away from its centre and away from a sample of the first pass.
    CHECK(std::abs(card_value(emit_x1("flux", "2u*tanh(i/2)+0.1u*i", -3.0, 10.0), "Cpsi_X1") / 1.1e-6 - 1.0) < 1e-9);
    // On [2, 10] A the largest slope is at the low end, L(2) = 1 uH/cosh^2(1) + 0.1 uH.
    const double l2 = 1e-6 / (std::cosh(1.0) * std::cosh(1.0)) + 1e-7;
    CHECK(std::abs(card_value(emit_x1("flux", "2u*tanh(i/2)+0.1u*i", 2.0, 10.0), "Cpsi_X1") / l2 - 1.0) < 1e-6);
    // A narrow peak inside the range is found: C(v) = 0.1 nF + 10 nF/cosh^2((v - 37.3)/0.05) (a 50 mV-wide
    // bump at 37.3 V on a 0..400 V range, much narrower than a first-pass segment of 0.39 V).
    const std::string bump = emit_x1("charge", "0.1n*v+10n*0.05*tanh((v-37.3)/0.05)", 0.0, 400.0);
    CHECK(std::abs(card_value(bump, "Cq_X1") / 10.1e-9 - 1.0) < 1e-5);
    // An even Q(v) has a slope on a range (the old +-1 secant refused it): 1n*v^2 on [-1, 1] -> 2 nF at the ends.
    CHECK(std::abs(card_value(emit_x1("charge", "1n*v*v", -1.0, 1.0), "Cq_X1") / 2e-9 - 1.0) < 1e-6);
}

TEST_CASE("flux/charge expression evaluation: suffixes, operators and functions size the aux node",
          "[cias][natures]") {
    // Every term but 2meg*1p*i (2 uH) and 1e-3*abs(i)**2 is 0; on [-1, 1] A the largest slope is
    // 2e-6 + 2e-3*1 = 2.002 mH, at the ends.
    const std::string ng = emit_x1("flux",
        "2meg*1p*i + 0*pow(i,2) + 0*(i>0 ? 1 : 2) + 1e-3*abs(i)**2 + 0*pwr(i,3) + 0*max(i,0)*min(i,0) + 0*u(i)",
        -1.0, 1.0);
    CHECK_THAT(ng, ContainsSubstring("BX1 0 psi__X1 I=2e+14*(("));
    CHECK(std::abs(card_value(ng, "Cpsi_X1") / 2.002e-3 - 1.0) < 1e-6);
    // A sibling current is probed with the own variable: 0.002*i(SNS) + 0.001*i has the slope of 3 mH.
    CHECK(std::abs(card_value(emit_x1("flux", "0.002*i(SNS)+0.001*i", -1.0, 1.0), "Cpsi_X1") / 3e-3 - 1.0) < 1e-9);
}

TEST_CASE("flux/charge: no stated range, no slope, or an expression that cannot be evaluated is a typed refusal",
          "[cias][natures]") {
    // The record states no variableRange: VariableRangeNotStated, for both natures; never an assumed range.
    for (const char* nature : {"charge", "flux"}) {
        INFO(nature);
        auto e = catch_error([&] { emit(behavioral_two_terminal(nature, "2.2n*v+2.2n*i")); });
        CHECK(reason_of(e) == CIAS::CiasConversionReason::VariableRangeNotStated);
        CHECK(field_of(e) == "behavioral.variableRange");
    }
    for (const char* expr : {"1n",               // constant: zero slope on the range
                             "sqrt(v)*1n",       // not finite inside the range (v < 0)
                             "1n*v+1n/v",        // not finite at 0, its reference
                             "1n*foo(v)",        // a function the evaluator does not have
                             "1n*v*time",        // an identifier that is not a variable of the atom
                             "1n*(v"}) {         // malformed
        INFO(expr);
        auto e = catch_error([&] { emit_x1("charge", expr, -1.0, 1.0); });
        CHECK(reason_of(e) == CIAS::CiasConversionReason::InvalidValue);
        CHECK(field_of(e) == "behavioral.expression");
    }
    // A stated range must have minimum < maximum (the schema cannot compare the two): InvalidValue.
    for (const auto& [lo, hi] : {std::make_pair(1.0, 1.0), std::make_pair(2.0, -2.0)}) {
        INFO(lo << " .. " << hi);
        auto e = catch_error([&] { emit_x1("flux", "2u*i", lo, hi); });
        CHECK(reason_of(e) == CIAS::CiasConversionReason::InvalidValue);
        CHECK(field_of(e) == "behavioral.variableRange");
    }
    // LTspice needs no range: its native Q= takes the expression as it is.
    CHECK_THAT(emit(behavioral_two_terminal("charge", "1n*v*v"), CIAS::CircuitSimulator::Ltspice),
               ContainsSubstring("CX1 a b Q=1n*x*x"));
}

// Ruling 216 (2026-12-22, ABT #3049): an integrated-driver MOSFET (SAS part.gateInterface 'integratedDriver', e.g.
// TI LMG3624) has no gate pin; the emitter refuses it with the typed reason IntegratedDriverNoGate naming
// part.gateInterface, before it reads a V_GS(th) (the record has none) and also when it carries a .model card.
TEST_CASE("an integratedDriver mosfet is refused with IntegratedDriverNoGate", "[cias][gateInterface][ruling216]") {
    auto with_interface = [](const char* gi) {
        json dev = fet_part("nChannel", 3.1, 0.155);
        auto& ds = dev["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"];
        ds["part"]["gateInterface"] = gi;
        return dev;
    };
    SECTION("no V_GS(th) printed: refused on the interface, not as a missing threshold") {
        json dev = with_interface("integratedDriver");
        dev["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase("gateThresholdVoltage");
        check_refused(dev, CIAS::CiasConversionReason::IntegratedDriverNoGate,
                      "manufacturerInfo.datasheetInfo.part.gateInterface");
    }
    SECTION("a V_GS(th) stored beside it does not make a gate pin") {
        check_refused(with_interface("integratedDriver"), CIAS::CiasConversionReason::IntegratedDriverNoGate,
                      "manufacturerInfo.datasheetInfo.part.gateInterface");
    }
    SECTION("a .model card does not make a gate pin either") {
        json dev = with_interface("integratedDriver");
        dev["semiconductor"]["mosfet"]["spiceModel"] = {{"modelType", "VDMOS"}, {"parameters", {{"vto", 1.7}}}};
        check_refused(dev, CIAS::CiasConversionReason::IntegratedDriverNoGate,
                      "manufacturerInfo.datasheetInfo.part.gateInterface");
    }
    SECTION("an unknown interface value is InvalidValue") {
        check_refused(with_interface("cascode"), CIAS::CiasConversionReason::InvalidValue,
                      "manufacturerInfo.datasheetInfo.part.gateInterface");
    }
    SECTION("externalGate keeps the gate-driven switch from its own V_GS(th)") {
        const std::string net = emit(fet_circuit(with_interface("externalGate")));
        CHECK_THAT(net, ContainsSubstring("SQ1 d s g s SW_Q1\n"));
        CHECK_THAT(net, ContainsSubstring(".model SW_Q1 SW(Vt=3.1 Vh=0.5 Ron=0.155 Roff=1e6)"));
    }
}

// ═══ Alf ruling 218 (2026-12-23, ABT #3049): SAS switching / recovery times are dimensionWithTolerance ═══
TEST_CASE("diode reverseRecoveryTime: {maximum} only resolves to TT; present without a bound is refused",
          "[cias][diodecard][trr]") {
    auto atom = [](json trr, bool withCard) {
        json elec = {{"forwardVoltage", 1.5}, {"forwardVoltageAt", 10.0}, {"reverseRecoveryTime", trr}};
        json ds = {{"electrical", elec}};
        if (withCard) ds["modelParams"] = {{"is", 1.53e-9}, {"n", 1.988}, {"rs", 0.0371}};
        return json{{"semiconductor", {{"diode", {{"manufacturerInfo", {{"name", "Vendor"},
                      {"datasheetInfo", ds}}}}}}}};
    };
    for (bool withCard : {true, false}) {
        INFO("modelParams card: " << withCard);
        // A value printed only in the MAX column ({maximum}) resolves to that maximum.
        CHECK_THAT(emit(one_diode_circuit(atom({{"maximum", 4e-9}}, withCard))), ContainsSubstring(" TT=4e-09"));
        // min/typ/max: the typical (nominal) is used.
        CHECK_THAT(emit(one_diode_circuit(atom({{"minimum", 1e-9}, {"nominal", 3e-9}, {"maximum", 5e-9}}, withCard))),
                   ContainsSubstring(" TT=3e-09"));
        // Present but no bound: refused, never a card without TT.
        for (const json& bad : {json::object(), json{{"nominal", "fast"}}, json("4 ns")}) {
            INFO("trr = " << bad.dump());
            const auto e = catch_error([&] { emit(one_diode_circuit(atom(bad, withCard))); });
            CHECK(reason_of(e) == CIAS::CiasConversionReason::InvalidValue);
            CHECK(field_of(e) == std::optional<std::string>("manufacturerInfo.datasheetInfo.electrical.reverseRecoveryTime"));
        }
        // Absent stays absent: no TT, no refusal.
        json none = atom({{"nominal", 1e-9}}, withCard);
        none["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase("reverseRecoveryTime");
        CHECK_THAT(emit(one_diode_circuit(none)), !ContainsSubstring("TT="));
    }
}
