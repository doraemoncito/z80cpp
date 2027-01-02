// Prueba del rastreador de memoria opcional (include/z80_memory_tracker.h).
// Define un bus de seguimiento (RAM + MemoryTracker) cuyos métodos *Impl
// invocan los hooks del rastreador, y ejecuta programas pequeños para verificar
// el etiquetado de código/datos/SMC, el descubrimiento de objetivos de salto y
// las marcas de actividad. Sigue el patrón de prueba existente: un acumulador
// TestResults y un main() envuelto en try/catch.

#include "../include/z80.h"
#include "../include/z80_bus_interface.h"
#include "../include/z80_memory_tracker.h"
#include "z80_test_support.h"

#include <array>
#include <cstdint>
#include <iostream>

namespace {

using z80_test_support::expect;
using z80_test_support::expectEqual;
using z80_test_support::reportResults;
using z80_test_support::TestResults;

// Bus mínimo con un MemoryTracker: los métodos *Impl reenvían a la RAM y
// avisan al rastreador, igual que haría una máquina real que activa la
// funcionalidad.
class TrackingBus : public Z80BusInterface<TrackingBus> {
  public:
    Z80<TrackingBus> cpu;
    std::array<uint8_t, 0x10000> ram{};
    MemoryTracker tracker;
    bool intActive{false};

    TrackingBus() : cpu(*this) {
        cpu.reset();
    }

    uint8_t fetchOpcodeImpl(uint16_t address) {
        const uint8_t opcode = ram[address];
        tracker.onFetchOpcode(address, opcode);
        return opcode;
    }

    uint8_t peek8Impl(uint16_t address) {
        const uint8_t value = ram[address];
        tracker.onPeek8(address, value);
        return value;
    }

    void poke8Impl(uint16_t address, uint8_t value) {
        ram[address] = value;
        tracker.onPoke8(address);
    }

    uint16_t peek16Impl(uint16_t address) {
        const auto nextAddress = static_cast<uint16_t>(address + 1);
        const auto value = static_cast<uint16_t>(ram[address] | (static_cast<uint16_t>(ram[nextAddress]) << 8));
        tracker.onPeek16(address, value);
        return value;
    }

    void poke16Impl(uint16_t address, RegisterPair word) {
        ram[address] = word.byte8.lo;
        ram[static_cast<uint16_t>(address + 1)] = word.byte8.hi;
        tracker.onPoke16(address);
    }

    static uint8_t inPortImpl(uint16_t /*port*/) {
        return 0xff;
    }

    static void outPortImpl(uint16_t /*port*/, uint8_t /*value*/) {
    }

    static void addressOnBusImpl(uint16_t /*address*/, int32_t /*wstates*/) {
    }

    static void interruptHandlingTimeImpl(int32_t /*wstates*/) {
    }

    bool isActiveINTImpl() const {
        return intActive;
    }
};

// Ejecuta instrucciones hasta que la CPU queda en HALT (o se agota el límite),
// para los programas que terminan en HALT.
void runUntilHalted(TrackingBus& bus, int maxSteps) {
    for (int step = 0; step < maxSteps && !bus.cpu.isHalted(); ++step) {
        bus.cpu.execute();
    }
}

// Escenario 1: etiquetado de código. Una secuencia NOP/LD y una instrucción
// DD 21 nn nn: todos los bytes ejecutados (opcodes, operandos, prefijo) son
// código; los bytes nn del operando no quedan sólo como datos.
void scenarioCodeTagging(TestResults& results) {
    TrackingBus bus;
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0x00; // NOP
    bus.ram[0x0101] = 0x3e; // LD A,42h
    bus.ram[0x0102] = 0x42;
    bus.ram[0x0103] = 0xdd; // LD IX,1234h
    bus.ram[0x0104] = 0x21;
    bus.ram[0x0105] = 0x34;
    bus.ram[0x0106] = 0x12;
    bus.ram[0x0107] = 0x76; // HALT

    runUntilHalted(bus, 16);

    expect(results, bus.tracker.isCode(0x0100), "NOP opcode is code");
    expect(results, bus.tracker.isCode(0x0101) && bus.tracker.isCode(0x0102), "LD A,n opcode and operand are code");
    expect(results, bus.tracker.isCode(0x0103), "DD prefix byte is code");
    expect(results, bus.tracker.isCode(0x0104), "LD IX,nn sub-opcode is code");
    expect(results, bus.tracker.isCode(0x0105) && bus.tracker.isCode(0x0106), "LD IX,nn operand bytes are code");
    expect(results, !bus.tracker.isData(0x0105) && !bus.tracker.isData(0x0106),
           "LD IX,nn operand bytes are not data-only");
    expect(results, bus.tracker.isCode(0x0107), "HALT opcode is code");
}

// Escenario 2: etiquetado de datos. LD A,(HL) leyendo un área de datos la
// marca como datos (no código); los bytes de pila de PUSH/POP también son datos.
void scenarioDataTagging(TestResults& results) {
    TrackingBus bus;
    bus.cpu.setRegPC(0x0100);
    bus.cpu.setRegSP(0x8000);
    bus.ram[0x2000] = 0x55; // dato de prueba
    bus.ram[0x0100] = 0x21; // LD HL,2000h
    bus.ram[0x0101] = 0x00;
    bus.ram[0x0102] = 0x20;
    bus.ram[0x0103] = 0x7e; // LD A,(HL)
    bus.ram[0x0104] = 0xc5; // PUSH BC
    bus.ram[0x0105] = 0xc1; // POP BC
    bus.ram[0x0106] = 0x76; // HALT

    runUntilHalted(bus, 16);

    expect(results, bus.tracker.isData(0x2000) && !bus.tracker.isCode(0x2000), "LD A,(HL) target is data, not code");
    expect(results, bus.tracker.isData(0x7fff) && !bus.tracker.isCode(0x7fff), "PUSH high stack byte is data");
    expect(results, bus.tracker.isData(0x7ffe) && !bus.tracker.isCode(0x7ffe), "PUSH low stack byte is data");
    expect(results, bus.tracker.isCode(0x0100), "program opcode stays code");
}

// Escenario 3: descubrimiento de objetivos de salto/llamada. JR, JP, CALL y RST
// dejan sus objetivos como código (vía fetch) y el rastreador informa la clase
// de ramificación (y el objetivo capturado cuando es observable).
void scenarioBranchDiscovery(TestResults& results) {
    TrackingBus bus;

    // JP nn -> 0x0210.
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0xc3; // JP nn
    bus.ram[0x0101] = 0x10;
    bus.ram[0x0102] = 0x02;
    bus.ram[0x0210] = 0x76; // HALT
    bus.cpu.execute();      // JP
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::Jp, "JP nn reports Jp");
    expect(results, bus.tracker.hasBranchTarget() && bus.tracker.branchTarget() == 0x0210,
           "JP nn captures target 0x0210");
    bus.cpu.execute(); // fetch del objetivo
    expect(results, bus.tracker.isCode(0x0210), "JP target becomes code via fetch");

    // JR +5 -> 0x0107.
    bus.tracker.reset();
    bus.ram.fill(0);
    bus.cpu.reset();
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0x18; // JR +5
    bus.ram[0x0101] = 0x05;
    bus.ram[0x0107] = 0x76; // HALT
    bus.cpu.execute();      // JR
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::Jr, "JR reports Jr");
    expect(results, bus.tracker.hasBranchTarget() && bus.tracker.branchTarget() == 0x0107, "JR captures target 0x0107");
    bus.cpu.execute(); // fetch del objetivo
    expect(results, bus.tracker.isCode(0x0107), "JR target becomes code via fetch");

    // CALL nn -> 0x0210, luego RET.
    bus.tracker.reset();
    bus.ram.fill(0);
    bus.cpu.reset();
    bus.cpu.setRegPC(0x0100);
    bus.cpu.setRegSP(0x8000);
    bus.ram[0x0100] = 0xcd; // CALL nn
    bus.ram[0x0101] = 0x10;
    bus.ram[0x0102] = 0x02;
    bus.ram[0x0103] = 0x76; // HALT (dirección de retorno)
    bus.ram[0x0210] = 0xc9; // RET
    bus.cpu.execute();      // CALL
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::Call, "CALL nn reports Call");
    expect(results, bus.tracker.hasBranchTarget() && bus.tracker.branchTarget() == 0x0210,
           "CALL nn captures target 0x0210");
    bus.cpu.execute(); // fetch del objetivo (RET)
    expect(results, bus.tracker.isCode(0x0210), "CALL target becomes code via fetch");
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::Ret, "RET reports Ret");

    // RST 38h -> 0x0038.
    bus.tracker.reset();
    bus.ram.fill(0);
    bus.cpu.reset();
    bus.cpu.setRegPC(0x0100);
    bus.cpu.setRegSP(0x8000);
    bus.ram[0x0100] = 0xff; // RST 38h
    bus.ram[0x0038] = 0x76; // HALT
    bus.cpu.execute();      // RST
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::Rest, "RST reports Rest");
    expect(results, bus.tracker.hasBranchTarget() && bus.tracker.branchTarget() == 0x0038,
           "RST captures vector 0x0038");
    bus.cpu.execute(); // fetch del objetivo
    expect(results, bus.tracker.isCode(0x0038), "RST target becomes code via fetch");
}

// Escenario 4: código de automodificación. La rutina escribe uno de sus propios
// bytes de código y luego ejecuta el byte modificado: isSMC es cierto para esa
// dirección.
void scenarioSelfModifyingCode(TestResults& results) {
    TrackingBus bus;
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0x3e; // LD A,00h  (se parcheará a NOP)
    bus.ram[0x0101] = 0x00;
    bus.ram[0x0102] = 0x32; // LD (0100h),A
    bus.ram[0x0103] = 0x00;
    bus.ram[0x0104] = 0x01;
    bus.ram[0x0105] = 0xc3; // JP 0100h
    bus.ram[0x0106] = 0x00;
    bus.ram[0x0107] = 0x01;

    bus.cpu.execute(); // LD A,00h
    bus.cpu.execute(); // LD (0100h),A -> escribe 0x00 en 0x0100 (código) => SMC
    bus.cpu.execute(); // JP 0100h
    bus.cpu.execute(); // ejecuta el byte parcheado (ahora NOP)

    expect(results, bus.ram[0x0100] == 0x00, "self-modified byte was written");
    expect(results, bus.tracker.isSMC(0x0100), "write to own code byte sets SMC");
    expect(results, bus.tracker.isCode(0x0100), "self-modified byte remains code");
}

// Escenario 5: marcas de actividad. Una rutina no tocada queda sin etiquetar;
// lastAccess avanza para el código ejecutado y se queda en 0 para el código
// dormente; reset() limpia todo el estado.
void scenarioActivityStamps(TestResults& results) {
    TrackingBus bus;
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0x00; // NOP (ejecutado)
    bus.ram[0x0101] = 0x76; // HALT
    bus.ram[0x0200] = 0x00; // NOP dormente (nunca ejecutado)

    runUntilHalted(bus, 8);

    expect(results, bus.tracker.lastAccess(0x0100) > 0, "executed code has a non-zero stamp");
    expect(results, bus.tracker.lastAccess(0x0101) > 0, "HALT has a non-zero stamp");
    expectEqual(results, bus.tracker.lastAccess(0x0200), 0u, "dormant code stamp stays zero");
    expect(results, !bus.tracker.isCode(0x0200) && !bus.tracker.isData(0x0200), "untouched routine is untagged");

    bus.tracker.reset();
    expectEqual(results, bus.tracker.lastAccess(0x0100), 0u, "reset clears stamps");
    expect(results, !bus.tracker.isCode(0x0100), "reset clears code bits");
    expectEqual(results, bus.tracker.accessCount(), 0u, "reset clears the access counter");
    expect(results, bus.tracker.lastBranchKind() == MemoryTracker::BranchKind::None, "reset clears branch state");
}

// Escenario 6: salto condicional. Sólo se etiqueta el camino tomado; el camino
// no tomado queda sin etiquetar.
void scenarioConditionalJump(TestResults& results) {
    TrackingBus bus;
    bus.cpu.setRegPC(0x0100);
    bus.ram[0x0100] = 0x3e; // LD A,00h
    bus.ram[0x0101] = 0x00;
    bus.ram[0x0102] = 0xfe; // CP 00h  (A==0 => Z=1)
    bus.ram[0x0103] = 0x00;
    bus.ram[0x0104] = 0x28; // JR Z,+3  (tomado) -> 0x0109
    bus.ram[0x0105] = 0x03;
    bus.ram[0x0106] = 0x00; // NOP (camino no tomado)
    bus.ram[0x0107] = 0x18; // JR -2   (camino no tomado)
    bus.ram[0x0108] = 0xfe;
    bus.ram[0x0109] = 0x76; // HALT (objetivo tomado)

    runUntilHalted(bus, 16);

    expect(results, bus.tracker.isCode(0x0109), "taken conditional-jump target is code");
    expect(results, !bus.tracker.isCode(0x0106), "untaken path byte 0x0106 is not code");
    expect(results, !bus.tracker.isCode(0x0107), "untaken path byte 0x0107 is not code");
}

// Escenario 7: casos extrema. Un prefijo encadenado (DD FD ...) etiqueta cada
// byte de prefijo; un borde de prefijo (DD seguido de un opcode normal, que el
// núcleo ejecuta como instrucción normal) se decodifica sin corromper la
// clasificación de la instrucción siguiente.
void scenarioCornerCases(TestResults& results) {
    // 7a: prefijo encadenado DD FD 21 nn nn (LD IY,nn).
    {
        TrackingBus bus;
        bus.cpu.setRegPC(0x0100);
        bus.ram[0x0100] = 0xdd; // DD (prefijo encadenado)
        bus.ram[0x0101] = 0xfd; // FD (prefijo encadenado)
        bus.ram[0x0102] = 0x21; // LD IY,nn
        bus.ram[0x0103] = 0x34;
        bus.ram[0x0104] = 0x12;
        bus.ram[0x0105] = 0x76; // HALT

        runUntilHalted(bus, 16);

        expect(results, bus.tracker.isCode(0x0100), "chained prefix DD is code");
        expect(results, bus.tracker.isCode(0x0101), "chained prefix FD is code");
        expect(results, bus.tracker.isCode(0x0102), "LD IY,nn sub-opcode is code");
        expect(results, bus.tracker.isCode(0x0103) && bus.tracker.isCode(0x0104), "LD IY,nn operand bytes are code");
    }

    // 7b: borde de prefijo DD seguido de un opcode normal (0x3E LD A,n), que el
    // núcleo trata como instrucción normal. La instrucción siguiente debe
    // seguir clasificándose correctamente.
    {
        TrackingBus bus;
        bus.cpu.setRegPC(0x0100);
        bus.ram[0x0100] = 0xdd; // DD (prefijo)
        bus.ram[0x0101] = 0x3e; // LD A,n tras DD -> el núcleo lo ejecuta como normal
        bus.ram[0x0102] = 0x42;
        bus.ram[0x0103] = 0x00; // NOP (instrucción siguiente)
        bus.ram[0x0104] = 0x76; // HALT

        runUntilHalted(bus, 16);

        expect(results, bus.tracker.isCode(0x0100), "prefix-edge DD byte is code");
        expect(results, bus.tracker.isCode(0x0101) && bus.tracker.isCode(0x0102), "prefix-edge LD A,n bytes are code");
        expect(results, bus.tracker.isCode(0x0103), "instruction after prefix edge is still code");
        expect(results, bus.tracker.isCode(0x0104), "HALT after prefix edge is code");
    }
}

} // namespace

int main() {
    try {
        TestResults results;
        scenarioCodeTagging(results);
        scenarioDataTagging(results);
        scenarioBranchDiscovery(results);
        scenarioSelfModifyingCode(results);
        scenarioActivityStamps(results);
        scenarioConditionalJump(results);
        scenarioCornerCases(results);
        return reportResults("z80_memory_tracker_test", results);
    } catch (const std::exception& exception) {
        std::cout << "FAIL: Unexpected exception: " << exception.what() << std::endl;
        return 1;
    }
}