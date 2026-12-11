//! Just enough x86-64 to read the code a compiler writes to fill in tables at
//! startup.
//!
//! The decoder knows the length of any ordinary instruction (legacy, REX,
//! 0F / 0F38 / 0F3A maps, VEX and EVEX), so a function can be walked from its
//! first byte to its last. The emulator then follows the few things that code
//! does: load addresses and constants into registers, copy pointers out of
//! tables, and store all of it into memory. Everything else only makes the
//! registers it touches unknown.

use std::collections::HashMap;

use super::pe::PeImage;
use super::reflection::IMPORT_TOKEN_BASE;

#[derive(Clone, Copy, Debug, Default)]
pub struct Instruction {
    pub length: usize,
    /// 0 one-byte, 1 = 0F, 2 = 0F38, 3 = 0F3A (VEX/EVEX map numbers likewise).
    pub map: u8,
    pub opcode: u8,
    pub has_modrm: bool,
    pub modrm_mod: u8,
    /// Reg and Rm include the REX/VEX extension bits.
    pub reg: usize,
    pub rm: usize,
    pub base: Option<usize>,
    pub index: Option<usize>,
    pub scale: u64,
    pub displacement: i64,
    pub rip_relative: bool,
    pub immediate: i64,
    pub rex_w: bool,
    pub operand16: bool,
    pub rep_f3: bool,
    pub rep_f2: bool,
    pub vex: bool,
    pub vex_l: u8,
    pub vex_vvvv: usize,
}

impl Instruction {
    /// A memory operand is present (ModRM with mod != 3).
    pub fn has_memory(&self) -> bool {
        self.has_modrm && self.modrm_mod != 3
    }
}

fn set_pp(ins: &mut Instruction, pp: u8) {
    match pp {
        1 => ins.operand16 = true,
        2 => ins.rep_f3 = true,
        3 => ins.rep_f2 = true,
        _ => {}
    }
}

fn has_modrm(map: u8, opcode: u8) -> bool {
    match map {
        2 | 3 => true,
        1 => !matches!(opcode, 0x05..=0x09 | 0x0B | 0x0E | 0x30..=0x35 | 0x37 | 0x77 | 0x80..=0x8F | 0xA0..=0xA2 | 0xA8..=0xAA | 0xC8..=0xCF),
        _ => match opcode {
            0x00..=0x3F => (opcode & 7) < 4 && !matches!(opcode, 0x26 | 0x2E | 0x36 | 0x3E),
            0x62 | 0x63 | 0x69 | 0x6B => true,
            0x80..=0x8F => true,
            0xC0 | 0xC1 | 0xC6 | 0xC7 => true,
            0xD0..=0xD3 => true,
            0xD8..=0xDF => true,
            0xF6 | 0xF7 | 0xFE | 0xFF => true,
            _ => false,
        },
    }
}

fn immediate_size(map: u8, opcode: u8, ins: &Instruction, reg_field: usize) -> usize {
    let operand32 = if ins.operand16 { 2 } else { 4 };
    match map {
        3 => 1,
        2 => 0,
        1 => match opcode {
            0x80..=0x8F => 4,
            0x70..=0x73 | 0xA4 | 0xAC | 0xBA | 0xC2 | 0xC4..=0xC6 => 1,
            _ => 0,
        },
        _ => match opcode {
            0x00..=0x3F if opcode & 7 == 4 => 1,
            0x00..=0x3F if opcode & 7 == 5 => operand32,
            0x68 | 0x69 => operand32,
            0x6A | 0x6B => 1,
            0x70..=0x7F => 1,
            0x80 | 0x82 | 0x83 => 1,
            0x81 => operand32,
            0xA0..=0xA3 => 8,
            0xA8 => 1,
            0xA9 => operand32,
            0xB0..=0xB7 => 1,
            0xB8..=0xBF => {
                if ins.rex_w {
                    8
                } else {
                    operand32
                }
            }
            0xC0 | 0xC1 | 0xC6 => 1,
            0xC7 => operand32,
            0xC2 | 0xCA => 2,
            0xC8 => 3,
            0xCD => 1,
            0xE0..=0xE7 => 1,
            0xE8 | 0xE9 => 4,
            0xEB => 1,
            0xF6 => {
                if reg_field < 2 {
                    1
                } else {
                    0
                }
            }
            0xF7 => {
                if reg_field < 2 {
                    operand32
                } else {
                    0
                }
            }
            _ => 0,
        },
    }
}

/// Decodes the instruction at `address`, or `None` if it is not readable or not well formed.
pub fn decode(image: &PeImage, address: u64) -> Option<Instruction> {
    let mut bytes = [0u8; 16];
    if !image.read(address, &mut bytes) {
        // Near the end of a section: read what there is.
        let mut n = 15;
        while n > 0 && !image.read(address, &mut bytes[..n]) {
            n -= 1;
        }
        if n == 0 {
            return None;
        }
    }
    decode_bytes(&bytes)
}

pub fn decode_bytes(bytes: &[u8; 16]) -> Option<Instruction> {
    let mut ins = Instruction { scale: 1, ..Default::default() };
    let mut at = 0usize;
    let mut rex = 0u8;
    let b = |i: usize| -> Option<u8> { bytes.get(i).copied() };

    while at < 15 {
        match bytes[at] {
            0x66 => ins.operand16 = true,
            0xF3 => ins.rep_f3 = true,
            0xF2 => ins.rep_f2 = true,
            0xF0 | 0x2E | 0x36 | 0x3E | 0x26 | 0x64 | 0x65 | 0x67 => {}
            _ => break,
        }
        at += 1;
    }
    if (0x40..=0x4F).contains(&b(at)?) {
        rex = b(at)?;
        at += 1;
    }
    ins.rex_w = rex & 8 != 0;
    let mut rex_r = if rex & 4 != 0 { 8 } else { 0 };
    let mut rex_x = if rex & 2 != 0 { 8 } else { 0 };
    let mut rex_b = if rex & 1 != 0 { 8 } else { 0 };

    let mut opcode = b(at)?;
    at += 1;
    let mut map = 0u8;

    if opcode == 0xC4 || opcode == 0xC5 {
        // VEX: always valid in 64-bit mode.
        ins.vex = true;
        if opcode == 0xC5 {
            let b1 = b(at)?;
            at += 1;
            rex_r = if b1 & 0x80 == 0 { 8 } else { 0 };
            ins.vex_vvvv = ((!b1 >> 3) & 15) as usize;
            ins.vex_l = (b1 >> 2) & 1;
            set_pp(&mut ins, b1 & 3);
            map = 1;
        } else {
            let b1 = b(at)?;
            let b2 = b(at + 1)?;
            at += 2;
            rex_r = if b1 & 0x80 == 0 { 8 } else { 0 };
            rex_x = if b1 & 0x40 == 0 { 8 } else { 0 };
            rex_b = if b1 & 0x20 == 0 { 8 } else { 0 };
            map = b1 & 0x1F;
            ins.rex_w = b2 & 0x80 != 0;
            ins.vex_vvvv = ((!b2 >> 3) & 15) as usize;
            ins.vex_l = (b2 >> 2) & 1;
            set_pp(&mut ins, b2 & 3);
        }
        opcode = b(at)?;
        at += 1;
    } else if opcode == 0x62 {
        // EVEX.
        ins.vex = true;
        let p0 = b(at)?;
        let p1 = b(at + 1)?;
        at += 3;
        rex_r = if p0 & 0x80 == 0 { 8 } else { 0 };
        rex_x = if p0 & 0x40 == 0 { 8 } else { 0 };
        rex_b = if p0 & 0x20 == 0 { 8 } else { 0 };
        map = p0 & 3;
        ins.rex_w = p1 & 0x80 != 0;
        set_pp(&mut ins, p1 & 3);
        opcode = b(at)?;
        at += 1;
    } else if opcode == 0x0F {
        map = 1;
        opcode = b(at)?;
        at += 1;
        if opcode == 0x38 {
            map = 2;
            opcode = b(at)?;
            at += 1;
        } else if opcode == 0x3A {
            map = 3;
            opcode = b(at)?;
            at += 1;
        }
    }

    ins.map = map;
    ins.opcode = opcode;
    ins.has_modrm = has_modrm(map, opcode);

    let disp32 = |at: usize| -> Option<i64> { Some(i32::from_le_bytes(bytes.get(at..at + 4)?.try_into().ok()?) as i64) };

    if ins.has_modrm {
        if at >= 15 {
            return None;
        }
        let modrm = b(at)?;
        at += 1;
        ins.modrm_mod = modrm >> 6;
        ins.reg = (((modrm >> 3) & 7) as usize) | rex_r;
        let rm = (modrm & 7) as usize;
        if ins.modrm_mod != 3 && rm == 4 {
            let sib = b(at)?;
            at += 1;
            ins.scale = 1 << (sib >> 6);
            let index = (((sib >> 3) & 7) as usize) | rex_x;
            ins.index = if index == 4 { None } else { Some(index) };
            let base = (sib & 7) as usize;
            if base == 5 && ins.modrm_mod == 0 {
                ins.base = None;
                ins.displacement = disp32(at)?;
                at += 4;
            } else {
                ins.base = Some(base | rex_b);
            }
            ins.rm = 4 | rex_b;
        } else if ins.modrm_mod == 0 && rm == 5 {
            ins.rip_relative = true;
            ins.displacement = disp32(at)?;
            ins.rm = 5;
            at += 4;
        } else {
            ins.rm = rm | rex_b;
            if ins.modrm_mod != 3 {
                ins.base = Some(rm | rex_b);
            }
        }
        if ins.modrm_mod == 1 {
            ins.displacement = b(at)? as i8 as i64;
            at += 1;
        } else if ins.modrm_mod == 2 {
            ins.displacement = disp32(at)?;
            at += 4;
        }
    } else {
        ins.rm = (opcode & 7) as usize | rex_b;
    }

    let size = immediate_size(map, opcode, &ins, ins.reg & 7);
    if size > 0 {
        if at + size > 16 {
            return None;
        }
        let s = &bytes[at..at + size];
        ins.immediate = match size {
            1 => s[0] as i8 as i64,
            2 => i16::from_le_bytes([s[0], s[1]]) as i64,
            4 => i32::from_le_bytes(s.try_into().ok()?) as i64,
            8 => i64::from_le_bytes(s.try_into().ok()?),
            3 => u16::from_le_bytes([s[0], s[1]]) as i64 | ((s[2] as i64) << 16),
            _ => 0,
        };
        at += size;
    }
    ins.length = at;
    (at <= 15).then_some(ins)
}

/// The function's own stack, so values it spills and reloads keep their value.
const STACK_TOP: u64 = 0x0000_7FF0_0000_0000;

fn on_stack(address: u64) -> bool {
    address >= STACK_TOP - 0x100000 && address < STACK_TOP + 0x10000
}

/// Runs straight-line startup code and keeps what it writes.
///
/// Registers hold a value when the code put a known one there and nothing
/// since has made it unknown. Branches are not followed: initializers that
/// build constant tables are a single run of loads and stores, and a store
/// whose value is unknown is simply not made.
pub struct Emulator {
    registers: [Option<u64>; 16],
    vectors: [Option<[u8; 32]>; 32],
    stack: HashMap<u64, u8>,
    pub instructions: u64,
    pub stores: u64,
}

impl Emulator {
    pub fn new() -> Self {
        Self { registers: [None; 16], vectors: [None; 32], stack: HashMap::new(), instructions: 0, stores: 0 }
    }

    pub fn run(&mut self, image: &mut PeImage, start: u64, end: u64) {
        self.registers = [None; 16];
        self.vectors = [None; 32];
        self.stack.clear();
        self.registers[4] = Some(STACK_TOP);

        let mut address = start;
        while address < end {
            let Some(ins) = decode(image, address) else { return };
            if ins.length == 0 {
                return;
            }
            let next = address + ins.length as u64;
            self.instructions += 1;

            // An unconditional jump forward skips the other side of an if/else:
            // running both would leave the registers as the second side set them.
            if ins.map == 0 && (ins.opcode == 0xEB || ins.opcode == 0xE9) {
                let target = next.wrapping_add(ins.immediate as u64);
                address = if target > address && target < end { target } else { next };
                continue;
            }
            self.step(image, &ins, next);
            address = next;
        }
    }

    fn address(&self, ins: &Instruction, next: u64) -> Option<u64> {
        if ins.rip_relative {
            return Some(next.wrapping_add(ins.displacement as u64));
        }
        if !ins.has_memory() {
            return None;
        }
        let mut value = ins.displacement as u64;
        if let Some(base) = ins.base {
            value = value.wrapping_add(self.registers[base]?);
        }
        if let Some(index) = ins.index {
            value = value.wrapping_add(self.registers[index]?.wrapping_mul(ins.scale));
        }
        Some(value)
    }

    fn store(&mut self, image: &mut PeImage, address: Option<u64>, value: Option<u64>, size: usize) {
        let Some(at) = address else { return };
        if on_stack(at) {
            for i in 0..size {
                match value {
                    Some(v) => {
                        self.stack.insert(at + i as u64, (v >> (8 * i)) as u8);
                    }
                    None => {
                        self.stack.remove(&(at + i as u64));
                    }
                }
            }
            return;
        }
        let Some(known) = value else { return };
        image.write(at, &known.to_le_bytes()[..size]);
        self.stores += 1;
    }

    fn load(&self, image: &PeImage, address: Option<u64>, size: usize) -> Option<u64> {
        let at = address?;
        // An import slot holds the imported function once the loader has run; here
        // it stands for the import itself, so a record copied from it still resolves by name.
        if size == 8 && image.imports.contains_key(&at) {
            return Some(IMPORT_TOKEN_BASE + (at - image.image_base));
        }
        if on_stack(at) {
            let mut value = 0u64;
            for i in 0..size {
                value |= (*self.stack.get(&(at + i as u64))? as u64) << (8 * i);
            }
            return Some(value);
        }
        let mut bytes = [0u8; 8];
        image.read(at, &mut bytes[..size]).then(|| u64::from_le_bytes(bytes))
    }

    fn set_register(&mut self, register: usize, value: Option<u64>, size: usize) {
        self.registers[register] = value.map(|v| if size == 4 { v & 0xFFFF_FFFF } else { v });
    }

    fn clobber_call(&mut self) {
        for r in [0, 1, 2, 8, 9, 10, 11] {
            self.registers[r] = None;
        }
        for v in 0..6 {
            self.vectors[v] = None;
        }
    }

    fn step(&mut self, image: &mut PeImage, ins: &Instruction, next: u64) {
        let size = if ins.rex_w {
            8
        } else if ins.operand16 {
            2
        } else {
            4
        };

        if ins.map == 0 {
            match ins.opcode {
                0x8D => {
                    // lea r, m
                    self.registers[ins.reg] = self.address(ins, next);
                    return;
                }
                0x89 => {
                    // mov r/m, r
                    if ins.modrm_mod == 3 {
                        self.set_register(ins.rm, self.registers[ins.reg], size);
                    } else {
                        let a = self.address(ins, next);
                        self.store(image, a, self.registers[ins.reg], size);
                    }
                    return;
                }
                0x88 => {
                    // mov r/m8, r8
                    if ins.modrm_mod == 3 {
                        self.registers[ins.rm] = None;
                    } else {
                        let a = self.address(ins, next);
                        self.store(image, a, self.registers[ins.reg], 1);
                    }
                    return;
                }
                0x8B => {
                    // mov r, r/m
                    let v = if ins.modrm_mod == 3 { self.registers[ins.rm] } else { self.load(image, self.address(ins, next), size) };
                    self.set_register(ins.reg, v, size);
                    return;
                }
                0xC7 => {
                    // mov r/m, imm
                    let value = if ins.rex_w {
                        ins.immediate as u64
                    } else if size == 2 {
                        ins.immediate as u16 as u64
                    } else {
                        ins.immediate as u32 as u64
                    };
                    if ins.modrm_mod == 3 {
                        self.set_register(ins.rm, Some(value), size);
                    } else {
                        let a = self.address(ins, next);
                        self.store(image, a, Some(value), size);
                    }
                    return;
                }
                0xC6 => {
                    // mov r/m8, imm8
                    if ins.modrm_mod == 3 {
                        self.registers[ins.rm] = None;
                    } else {
                        let a = self.address(ins, next);
                        self.store(image, a, Some(ins.immediate as u8 as u64), 1);
                    }
                    return;
                }
                0xB8..=0xBF => {
                    // mov r, imm
                    let v = if ins.rex_w { ins.immediate as u64 } else { ins.immediate as u32 as u64 };
                    self.set_register(ins.rm, Some(v), if ins.rex_w { 8 } else { 4 });
                    return;
                }
                0x31 | 0x33 if ins.modrm_mod == 3 && ins.reg == ins.rm => {
                    // xor r, r
                    self.registers[ins.reg] = Some(0);
                    return;
                }
                0x81 | 0x83 if ins.modrm_mod == 3 => {
                    // add/or/and/sub/xor r, imm
                    let operand = ins.immediate as u64;
                    let result = self.registers[ins.rm].and_then(|c| match ins.reg & 7 {
                        0 => Some(c.wrapping_add(operand)),
                        1 => Some(c | operand),
                        4 => Some(c & operand),
                        5 => Some(c.wrapping_sub(operand)),
                        6 => Some(c ^ operand),
                        _ => None,
                    });
                    self.registers[ins.rm] = result.map(|r| if ins.rex_w { r } else { r & 0xFFFF_FFFF });
                    return;
                }
                0x50..=0x57 => {
                    // push r
                    self.registers[4] = self.registers[4].map(|sp| sp.wrapping_sub(8));
                    let (sp, v) = (self.registers[4], self.registers[ins.rm]);
                    self.store(image, sp, v, 8);
                    return;
                }
                0x58..=0x5F => {
                    // pop r
                    self.registers[ins.rm] = self.load(image, self.registers[4], 8);
                    self.registers[4] = self.registers[4].map(|sp| sp.wrapping_add(8));
                    return;
                }
                0xE8 => {
                    // call: the callee may change any volatile register
                    self.clobber_call();
                    return;
                }
                0xFF if matches!(ins.reg & 7, 2 | 3) => {
                    self.clobber_call();
                    return;
                }
                _ => {}
            }
        } else if ins.map == 1 {
            match ins.opcode {
                // movups / movupd / movss / movsd / movaps / movdqa / movdqu
                0x10 | 0x28 | 0x6F => {
                    self.vectors[ins.reg] = if ins.modrm_mod == 3 {
                        self.vectors[ins.rm]
                    } else {
                        self.load_vector(image, self.address(ins, next), vector_size(ins))
                    };
                    return;
                }
                0x11 | 0x29 | 0x7F => {
                    if ins.modrm_mod == 3 {
                        self.vectors[ins.rm] = self.vectors[ins.reg];
                    } else {
                        let a = self.address(ins, next);
                        self.store_vector(image, a, self.vectors[ins.reg], vector_size(ins));
                    }
                    return;
                }
                0xD6 if ins.operand16 => {
                    // movq m64, xmm
                    let a = self.address(ins, next);
                    self.store_vector(image, a, self.vectors[ins.reg], 8);
                    return;
                }
                0x57 | 0xEF if ins.modrm_mod == 3 && (if ins.vex { ins.vex_vvvv == ins.rm } else { ins.reg == ins.rm }) => {
                    // xorps / pxor x, x
                    self.vectors[ins.reg] = Some([0; 32]);
                    return;
                }
                0x6E if ins.operand16 => {
                    // movd / movq xmm, r/m
                    let v = if ins.modrm_mod == 3 {
                        self.registers[ins.rm]
                    } else {
                        self.load(image, self.address(ins, next), if ins.rex_w { 8 } else { 4 })
                    };
                    self.vectors[ins.reg] = v.map(|v| {
                        let mut out = [0u8; 32];
                        out[..8].copy_from_slice(&v.to_le_bytes());
                        out
                    });
                    return;
                }
                0xB6 | 0xB7 | 0xBE | 0xBF => {
                    // movzx / movsx
                    self.registers[ins.reg] = None;
                    return;
                }
                _ => {}
            }
        }

        // Anything else: the destination register, when there is one, is no longer known.
        if ins.has_modrm && ins.map == 0 && ins.modrm_mod == 3 {
            self.registers[ins.reg] = None;
            self.registers[ins.rm] = None;
        }
        if ins.has_modrm
            && ins.map == 0
            && ins.modrm_mod != 3
            && matches!(ins.opcode, 0x03 | 0x0B | 0x13 | 0x1B | 0x23 | 0x2B | 0x33 | 0x63 | 0x69 | 0x6B)
        {
            self.registers[ins.reg] = None;
        }
        if matches!(ins.map, 1..=3) && ins.has_modrm {
            self.vectors[ins.reg] = None;
        }
    }

    fn load_vector(&self, image: &PeImage, address: Option<u64>, size: usize) -> Option<[u8; 32]> {
        let at = address?;
        let mut bytes = [0u8; 32];
        if on_stack(at) {
            for (i, slot) in bytes.iter_mut().enumerate().take(size) {
                *slot = *self.stack.get(&(at + i as u64))?;
            }
            return Some(bytes);
        }
        image.read(at, &mut bytes[..size]).then_some(bytes)
    }

    fn store_vector(&mut self, image: &mut PeImage, address: Option<u64>, value: Option<[u8; 32]>, size: usize) {
        let Some(at) = address else { return };
        if on_stack(at) {
            for i in 0..size {
                match value {
                    Some(v) => {
                        self.stack.insert(at + i as u64, v[i]);
                    }
                    None => {
                        self.stack.remove(&(at + i as u64));
                    }
                }
            }
            return;
        }
        let Some(v) = value else { return };
        image.write(at, &v[..size]);
        self.stores += 1;
    }
}

fn vector_size(ins: &Instruction) -> usize {
    if ins.map == 1 && (ins.opcode == 0x10 || ins.opcode == 0x11) {
        if ins.rep_f3 {
            return 4;
        }
        if ins.rep_f2 {
            return 8;
        }
    }
    if ins.vex && ins.vex_l == 1 { 32 } else { 16 }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn bytes(b: &[u8]) -> [u8; 16] {
        let mut out = [0u8; 16];
        out[..b.len()].copy_from_slice(b);
        out
    }

    #[test]
    fn lengths() {
        // lea rdx, [rip+0x12345678]
        let i = decode_bytes(&bytes(&[0x48, 0x8D, 0x15, 0x78, 0x56, 0x34, 0x12])).unwrap();
        assert_eq!((i.length, i.reg, i.rip_relative, i.displacement), (7, 2, true, 0x12345678));
        // mov qword ptr [rip+8], rax
        assert_eq!(decode_bytes(&bytes(&[0x48, 0x89, 0x05, 8, 0, 0, 0])).unwrap().length, 7);
        // mov dword ptr [rsp+0x20], 0x10
        assert_eq!(decode_bytes(&bytes(&[0xC7, 0x44, 0x24, 0x20, 0x10, 0, 0, 0])).unwrap().length, 8);
        // vmovups xmmword ptr [rip+0], xmm0
        assert_eq!(decode_bytes(&bytes(&[0xC5, 0xF8, 0x11, 0x05, 0, 0, 0, 0])).unwrap().length, 8);
        // movabs rax, imm64
        assert_eq!(decode_bytes(&bytes(&[0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8])).unwrap().length, 10);
        // call rel32
        assert_eq!(decode_bytes(&bytes(&[0xE8, 0, 0, 0, 0])).unwrap().length, 5);
    }
}
