//! D3D SM5 (DXBC) decoding of a cooked material's base-pass pixel shader, and recovery of the
//! expression DAG that feeds each material output pin.
//!
//! The instruction stream is walked once with a symbolic register file: every DAG node is one
//! decoded instruction (or a leaf operand), every edge carries the operand's swizzle and
//! modifiers. Ifs become per-lane "phi" nodes on their condition; values changed in a loop or
//! switch become opaque. UE4's deferred GBuffer layout maps render-target components to pins
//! (GBufferA = Normal, GBufferB = Metallic/Specular/Roughness, GBufferC = BaseColor/AO, scene
//! color = Emissive, discard = OpacityMask); translucent shaders write emissive and opacity.
//! Everything used here is serialized data.
//!
//! Ported from Prism's C# decompiler, which was vendored from FModel
//! (FModel/ViewModels/MaterialPixelShaderAnalyzer.cs, GPL-3.0).

use std::collections::{HashMap, HashSet};

use super::legacy::{ExpressionSet, Shader, ShaderMap};

pub type NodeId = usize;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SourceKind {
    Vector,
    Scalar,
    Texture,
}

/// A serialized material value the shader reads: a uniform expression by index, or a bound
/// texture (binding slot 0 = 2D, 1 = cube, 3 = volume, 4 = virtual; index within it).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct Source {
    pub kind: SourceKind,
    pub index: i32,
    pub slot: i32,
}

#[derive(Clone, Debug, Default)]
pub struct Node {
    /// A DXBC mnemonic, or "imm", "input", "cbrow", "sample", "append", "mask", "phi",
    /// "discard" or "opaque".
    pub op: String,
    pub args: Vec<Arg>,
    pub saturate: bool,
    pub constants: Option<Vec<f32>>,
    pub source: Option<Source>,
    pub detail: String,
    /// For "sample" nodes: node component -> texture channel.
    pub channel_map: Option<[i32; 4]>,
    /// Destination lanes the instruction wrote.
    pub lanes: Option<Vec<i32>>,
}

/// `name` and `Wiring::uses_gbuffer` are kept for debugging dumps.
#[allow(dead_code)]
#[derive(Clone, Debug, Default)]
pub struct Arg {
    pub node: NodeId,
    /// Component letters read ("xxy"); empty for the identity swizzle.
    pub swizzle: String,
    pub negate: bool,
    pub absolute: bool,
    pub name: String,
}

/// The recovered pixel shader: a node arena and the pin roots in the order they were found.
#[allow(dead_code)]
#[derive(Debug, Default)]
pub struct Wiring {
    pub nodes: Vec<Node>,
    pub pins: Vec<(String, NodeId)>,
    pub shader_type: String,
    pub uses_gbuffer: bool,
    /// Vertex factories the cooked map has shaders for: the meshes the material really rendered on.
    pub vertex_factories: Vec<String>,
    /// For a vertex shader analysed as a stage: every output component, as (semantic,
    /// component, node, node component).
    pub stage_outputs: Vec<(String, i32, NodeId, i32)>,
    /// What the base-pass vertex shader writes to each interpolant the pixel shader reads:
    /// (semantic, component) to (node, node component) in this arena. Empty without one.
    pub vertex_outputs: HashMap<(String, i32), (NodeId, i32)>,
    /// The vertex factory of that vertex shader (its input layout).
    pub vertex_factory: String,
    /// The material's NumCustomizedUVs: interpolated UVs below it are customized UVs.
    pub customized_uvs: i32,
    /// The shader draws a landscape.
    pub landscape: bool,
}

impl Wiring {
    fn add(&mut self, node: Node) -> NodeId {
        self.nodes.push(node);
        self.nodes.len() - 1
    }
    fn set_pin(&mut self, pin: &str, node: NodeId) {
        match self.pins.iter_mut().find(|(p, _)| p == pin) {
            Some(entry) => entry.1 = node,
            None => self.pins.push((pin.to_string(), node)),
        }
    }
    pub fn node(&self, id: NodeId) -> &Node {
        &self.nodes[id]
    }
}

// ------------------------------------------------------------------ entry point

/// Recovers the pin wiring from the base-pass pixel shaders of a legacy shader map: the first
/// candidate that decodes wins. With `landscape` only the landscape vertex factories' shaders
/// count: their interpolants hold the layer and weightmap coordinates.
pub fn analyze_legacy(map: &ShaderMap, uses_gbuffer: bool, landscape: bool) -> Result<Wiring, String> {
    let mut seen = HashSet::new();
    let mut candidates: Vec<&Shader> = map
        .shaders
        .iter()
        .filter(|s| s.material_buffer.is_some() && s.frequency == 3)
        .filter(|s| s.type_name.starts_with("TBasePassPS") && !s.type_name.to_ascii_lowercase().contains("mobile"))
        .filter(|s| !landscape || s.vertex_factory.contains("Landscape"))
        .filter(|s| {
            let key = s.resource.as_ref().map_or_else(|| s.type_name.clone(), |r| hex(&r.output_hash));
            seen.insert(key)
        })
        .collect();
    if candidates.is_empty() {
        return Err("no base-pass pixel shader found in the shader map".into());
    }
    // no-skylight/no-lightmap permutations carry the least non-material clutter
    candidates.sort_by_key(|c| {
        (c.type_name.to_ascii_lowercase().contains("skylight") as u8, (!c.type_name.contains("FNoLightMapPolicy")) as u8)
    });

    let mut last_error = "no base-pass pixel shader could be analyzed".to_string();
    for shader in candidates {
        let Some(resource) = &shader.resource else {
            last_error = format!("{}: shader has no resource", shader.type_name);
            continue;
        };
        if resource.code.is_empty() {
            last_error = format!("{}: compiled shader code is not inlined (stored in the shared shader library)", shader.type_name);
            continue;
        }
        match analyze_shader(shader, &resource.code, &map.set, uses_gbuffer, false) {
            Ok(mut wiring) => {
                wiring.shader_type = shader.type_name.clone();
                let mut vfs: Vec<String> = map.shaders.iter().map(|s| s.vertex_factory.clone()).filter(|v| !v.is_empty()).collect();
                vfs.sort();
                vfs.dedup();
                wiring.vertex_factories = vfs;
                wiring.landscape = landscape;
                if landscape {
                    return Ok(wiring);
                }
                if let Some(vs) = analyze_vertex(map, shader) {
                    attach_vertex(&mut wiring, vs);
                }
                return Ok(wiring);
            }
            Err(e) => last_error = e,
        }
    }
    Err(last_error)
}

/// The base-pass vertex shader that feeds a pixel shader's interpolants: the same light map
/// policy, the local vertex factory first (its input layout is known), then GPU skin.
fn analyze_vertex(map: &ShaderMap, pixel: &Shader) -> Option<Wiring> {
    let policy = pixel.type_name.strip_prefix("TBasePassPS").unwrap_or("");
    let mut candidates: Vec<&Shader> = map
        .shaders
        .iter()
        .filter(|s| s.material_buffer.is_some() && s.frequency == 0 && s.type_name.starts_with("TBasePassVS"))
        .filter(|s| s.vertex_factory == "FLocalVertexFactory" || s.vertex_factory.starts_with("TGPUSkinVertexFactory"))
        .collect();
    candidates.sort_by_key(|s| {
        (
            (s.vertex_factory != "FLocalVertexFactory") as u8,
            (s.type_name.strip_prefix("TBasePassVS").unwrap_or("") != policy) as u8,
            (!s.type_name.contains("FNoLightMapPolicy")) as u8,
        )
    });
    for shader in candidates {
        let Some(resource) = shader.resource.as_ref().filter(|r| !r.code.is_empty()) else { continue };
        if let Ok(mut w) = analyze_shader(shader, &resource.code, &map.set, false, true) {
            w.vertex_factory = shader.vertex_factory.clone();
            return Some(w);
        }
    }
    None
}

/// Moves a vertex shader's nodes into the pixel shader's arena and records its outputs.
fn attach_vertex(pixel: &mut Wiring, vertex: Wiring) {
    let offset = pixel.nodes.len();
    for mut node in vertex.nodes {
        for arg in node.args.iter_mut() {
            arg.node += offset;
        }
        pixel.nodes.push(node);
    }
    for (semantic, comp, node, node_comp) in vertex.stage_outputs {
        pixel.vertex_outputs.insert((semantic, comp), (node + offset, node_comp));
    }
    pixel.vertex_factory = vertex.vertex_factory;
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02X}")).collect()
}

fn analyze_shader(shader: &Shader, blob: &[u8], set: &ExpressionSet, uses_gbuffer: bool, vertex: bool) -> Result<Wiring, String> {
    let type_name = &shader.type_name;
    // blob layout on PC D3D: [FD3D11ShaderResourceTable][DXBC container][optional data]
    let mut pos = 0;
    let header = (|| -> Result<(Vec<u32>, Vec<u32>), String> {
        read_u32(blob, &mut pos)?; // ResourceTableBits
        let srv = read_resource_map(blob, &mut pos)?;
        read_resource_map(blob, &mut pos)?; // SamplerMap
        read_resource_map(blob, &mut pos)?; // UnorderedAccessViewMap
        read_resource_map(blob, &mut pos)?; // ResourceTableLayoutHashes
        let textures = read_resource_map(blob, &mut pos)?;
        Ok((srv, textures))
    })();
    let (srv_map, texture_map) = header.map_err(|e| format!("{type_name}: {e}"))?;
    if !has_dxbc_magic(blob, pos) {
        return Err(format!("{type_name}: shader bytecode is not D3D SM5 DXBC (platform not supported)"));
    }
    let container = parse_container(blob, pos, true).map_err(|e| format!("{type_name}: {e}"))?;
    if container.program[0] >> 16 != vertex as u32 {
        return Err(format!("{type_name}: DXBC program is not a {} shader", if vertex { "vertex" } else { "pixel" }));
    }
    let decoded = decode_program(&container.program);

    // constant buffer layout (FUniformExpressionSet::CreateBufferStruct): 2 uint4 rows per VT
    // stack, 1 uint4 per virtual texture, one float4 per vector expression, scalars packed 4 per
    // float4; the array index is the expression's identity
    let vec_base = set.vt_stacks.len() as i64 * 32 + set.textures_virtual as i64 * 16;
    let material_slot = match shader.material_buffer {
        Some(b) if b.bound => b.base_index as i64,
        _ => -1,
    };
    let context = Context {
        material_slot,
        vec_base,
        scalar_base: vec_base + set.vectors.len() as i64 * 16,
        vec_count: set.vectors.len() as i64,
        scalar_count: set.scalars.len() as i64,
        texture_by_register: texture_register_map(set, material_slot, &srv_map, &texture_map),
    };
    let mut wiring = Wiring { uses_gbuffer, ..Default::default() };
    build_pin_expressions(&decoded, &context, &container, uses_gbuffer, vertex, &mut wiring);
    Ok(wiring)
}

// ------------------------------------------------------------------ blob / container

fn read_u32(blob: &[u8], pos: &mut usize) -> Result<u32, String> {
    let v = blob.get(*pos..*pos + 4).ok_or("shader blob truncated")?;
    *pos += 4;
    Ok(u32::from_le_bytes(v.try_into().unwrap()))
}

fn read_resource_map(blob: &[u8], pos: &mut usize) -> Result<Vec<u32>, String> {
    let count = read_u32(blob, pos)? as usize;
    if count > 0xFFFF || *pos + count * 4 > blob.len() {
        return Err("unexpected shader resource table layout".into());
    }
    (0..count).map(|_| read_u32(blob, pos)).collect()
}

fn has_dxbc_magic(blob: &[u8], pos: usize) -> bool {
    blob.get(pos..pos + 4) == Some(b"DXBC")
}

fn u32_at(blob: &[u8], at: usize) -> u32 {
    blob.get(at..at + 4).map_or(0, |b| u32::from_le_bytes(b.try_into().unwrap()))
}

struct Container {
    output_reg_to_target: Vec<(i64, i32)>,
    /// Every non-render-target output: register and semantic with its index ("TEXCOORD2").
    outputs: Vec<(i64, String)>,
    program: Vec<u32>,
    input_semantics: HashMap<i64, String>,
}

fn c_string(blob: &[u8], start: usize) -> String {
    let end = blob[start.min(blob.len())..].iter().position(|&b| b == 0).map_or(blob.len(), |i| start + i);
    blob.get(start..end).map(|b| String::from_utf8_lossy(b).into_owned()).unwrap_or_default()
}

fn parse_container(blob: &[u8], start: usize, require_outputs: bool) -> Result<Container, String> {
    let mut pos = start + 20; // magic + 16-byte digest
    read_u32(blob, &mut pos)?; // version
    let total_size = read_u32(blob, &mut pos)? as usize;
    let chunk_count = read_u32(blob, &mut pos)? as usize;
    if total_size > blob.len() - start || chunk_count > 64 {
        return Err("malformed DXBC container".into());
    }
    let mut out = Container { output_reg_to_target: Vec::new(), outputs: Vec::new(), program: Vec::new(), input_semantics: HashMap::new() };
    let mut found_outputs = false;
    for i in 0..chunk_count {
        let chunk_start = start + u32_at(blob, start + 32 + i * 4) as usize;
        if chunk_start + 8 > blob.len() {
            continue;
        }
        let four_cc = &blob[chunk_start..chunk_start + 4];
        let chunk_size = u32_at(blob, chunk_start + 4) as usize;
        let data = chunk_start + 8;
        if data + chunk_size > blob.len() {
            continue;
        }
        match four_cc {
            b"OSGN" => {
                let count = u32_at(blob, data) as usize;
                for e in 0..count {
                    let element = data + 8 + e * 24;
                    if element + 24 > blob.len() {
                        break;
                    }
                    let register = u32_at(blob, element + 16);
                    if register == u32::MAX {
                        continue;
                    }
                    let name = c_string(blob, data + u32_at(blob, element) as usize);
                    if !name.to_ascii_uppercase().starts_with("SV_") {
                        out.outputs.push((register as i64, format!("{name}{}", u32_at(blob, element + 4))));
                    }
                    if name.eq_ignore_ascii_case("SV_Target") {
                        let target = u32_at(blob, element + 4) as i32;
                        match out.output_reg_to_target.iter_mut().find(|(r, _)| *r == register as i64) {
                            Some(entry) => entry.1 = target,
                            None => out.output_reg_to_target.push((register as i64, target)),
                        }
                    }
                }
                found_outputs = true;
            }
            b"ISGN" => {
                let count = u32_at(blob, data) as usize;
                if count <= 64 {
                    for e in 0..count {
                        let element = data + 8 + e * 24;
                        if element + 24 > blob.len() {
                            break;
                        }
                        let register = u32_at(blob, element + 16);
                        if register == u32::MAX {
                            continue;
                        }
                        let raw = c_string(blob, data + u32_at(blob, element) as usize);
                        if raw.is_empty() {
                            continue;
                        }
                        let name = format!("{raw}{}", u32_at(blob, element + 4));
                        out.input_semantics
                            .entry(register as i64)
                            .and_modify(|existing| *existing = format!("{existing} / {name}"))
                            .or_insert(name);
                    }
                }
            }
            b"SHEX" | b"SHDR" => {
                out.program = blob[data..data + chunk_size / 4 * 4].chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect();
            }
            _ => {}
        }
    }
    if !found_outputs && require_outputs {
        return Err("DXBC output signature (OSGN) chunk missing".into());
    }
    if out.program.len() < 2 {
        return Err("DXBC shader program (SHEX/SHDR) chunk missing".into());
    }
    Ok(out)
}

// ------------------------------------------------------------------ instruction decoding

const OPCODE_DISCARD: i32 = 13;
const OPCODE_DCL_CONSTANT_BUFFER: i32 = 89;
const OPCODE_CUSTOM_DATA: i32 = 53;

#[derive(Clone, Debug)]
struct Operand {
    ty: i32,
    swizzle: [i32; 4],
    mask: i32,
    index0: i64,
    index1: i64,
    dynamic0: bool,
    dynamic1: bool,
    index_dimension: i32,
    neg: bool,
    abs: bool,
    immediates: Option<Vec<u32>>,
}

impl Default for Operand {
    fn default() -> Self {
        Self {
            ty: 0,
            swizzle: [0, 1, 2, 3],
            mask: 0xF,
            index0: -1,
            index1: -1,
            dynamic0: false,
            dynamic1: false,
            index_dimension: 0,
            neg: false,
            abs: false,
            immediates: None,
        }
    }
}

#[derive(Clone, Debug)]
struct Instruction {
    opcode: i32,
    operands: Vec<Operand>,
    saturate: bool,
    test_non_zero: bool,
}

struct Decoded {
    instructions: Vec<Instruction>,
    resource_dimensions: HashMap<i64, i32>,
}

fn is_declaration(opcode: i32) -> bool {
    (88..=106).contains(&opcode) || (113..=116).contains(&opcode) || (143..=162).contains(&opcode)
}

fn decode_program(program: &[u32]) -> Decoded {
    let mut instructions = Vec::new();
    let mut resource_dimensions = HashMap::new();
    let mut pos = 2; // version + length tokens
    let length = (program[1] as usize).min(program.len());
    while pos < length {
        let token = program[pos];
        let opcode = (token & 0x7FF) as i32;
        if opcode == OPCODE_CUSTOM_DATA {
            if pos + 1 >= length {
                break;
            }
            let custom = program[pos + 1] as usize;
            if custom < 2 {
                break;
            }
            pos += custom;
            continue;
        }
        let instruction_length = ((token >> 24) & 0x7F) as usize;
        if instruction_length == 0 || pos + instruction_length > length {
            break;
        }
        let end = pos + instruction_length;
        if is_declaration(opcode) && opcode != OPCODE_DCL_CONSTANT_BUFFER {
            if opcode == 88 {
                // dcl_resource: dimension in token bits [15:11], operand is the t#
                let mut p = pos + 1;
                if let Some(op) = parse_operand(program, &mut p, end) {
                    if op.ty == 7 && !op.dynamic0 && op.index0 >= 0 {
                        resource_dimensions.insert(op.index0, ((token >> 11) & 0x1F) as i32);
                    }
                }
            }
            pos = end;
            continue;
        }
        // skip chained extended opcode tokens (sample controls etc.)
        let mut p = pos + 1;
        let mut current = token;
        while current & 0x8000_0000 != 0 && p < end {
            current = program[p];
            p += 1;
        }
        let mut operands = Vec::new();
        let mut malformed = false;
        while p < end {
            match parse_operand(program, &mut p, end) {
                Some(op) => operands.push(op),
                None => {
                    malformed = true;
                    break;
                }
            }
        }
        if !malformed && opcode != OPCODE_DCL_CONSTANT_BUFFER {
            instructions.push(Instruction {
                opcode,
                operands,
                saturate: token & (1 << 13) != 0,
                test_non_zero: token & (1 << 18) != 0,
            });
        }
        pos = end;
    }
    Decoded { instructions, resource_dimensions }
}

fn parse_operand(program: &[u32], pos: &mut usize, end: usize) -> Option<Operand> {
    if *pos >= end {
        return None;
    }
    let token = program[*pos];
    *pos += 1;
    let mut op = Operand::default();
    let component_count = match token & 3 {
        0 => 0,
        1 => 1,
        2 => 4,
        _ => return None, // N-component operands never appear in SM5 material shaders
    };
    if component_count == 4 {
        match (token >> 2) & 3 {
            0 => op.mask = ((token >> 4) & 0xF) as i32,
            1 => {
                op.swizzle = [
                    ((token >> 4) & 3) as i32,
                    ((token >> 6) & 3) as i32,
                    ((token >> 8) & 3) as i32,
                    ((token >> 10) & 3) as i32,
                ]
            }
            2 => {
                let c = ((token >> 4) & 3) as i32;
                op.swizzle = [c; 4];
                op.mask = 1 << c;
            }
            _ => {}
        }
    } else if component_count == 1 {
        op.swizzle = [0; 4];
        op.mask = 1;
    }
    op.ty = ((token >> 12) & 0xFF) as i32;
    op.index_dimension = ((token >> 20) & 3) as i32;

    // extended operand tokens (modifiers) chain on bit 31
    let mut extended = token & 0x8000_0000 != 0;
    while extended {
        if *pos >= end {
            return None;
        }
        let ext = program[*pos];
        if ext & 0x3F == 1 {
            let modifier = (ext >> 6) & 0xFF;
            op.neg = modifier == 1 || modifier == 3;
            op.abs = modifier == 2 || modifier == 3;
        }
        extended = ext & 0x8000_0000 != 0;
        *pos += 1;
    }

    if op.ty == 4 {
        let count = if component_count == 4 { 4 } else { 1 };
        if *pos + count > end {
            return None;
        }
        op.immediates = Some(program[*pos..*pos + count].to_vec());
        *pos += count;
        return Some(op);
    }
    if op.ty == 5 {
        *pos += if component_count == 4 { 4 } else { 1 } * 2;
        return (*pos <= end).then_some(op);
    }
    for i in 0..op.index_dimension {
        let representation = (token >> (22 + 3 * i)) & 7;
        let mut index = -1i64;
        let mut dynamic = false;
        match representation {
            0 => {
                if *pos >= end {
                    return None;
                }
                index = program[*pos] as i64;
                *pos += 1;
            }
            1 => {
                if *pos + 2 > end {
                    return None;
                }
                index = program[*pos] as i64;
                *pos += 2;
            }
            2 => {
                parse_operand(program, pos, end)?;
                dynamic = true;
            }
            3 => {
                if *pos >= end {
                    return None;
                }
                index = program[*pos] as i64;
                *pos += 1;
                parse_operand(program, pos, end)?;
                dynamic = true;
            }
            4 => {
                if *pos + 2 > end {
                    return None;
                }
                index = program[*pos] as i64;
                *pos += 2;
                parse_operand(program, pos, end)?;
                dynamic = true;
            }
            _ => return None,
        }
        if i == 0 {
            op.index0 = index;
            op.dynamic0 = dynamic;
        } else if i == 1 {
            op.index1 = index;
            op.dynamic1 = dynamic;
        }
    }
    Some(op)
}

// ------------------------------------------------------------------ texture registers

struct Context {
    material_slot: i64,
    vec_base: i64,
    scalar_base: i64,
    vec_count: i64,
    scalar_count: i64,
    texture_by_register: HashMap<i64, (i32, i32)>,
}

/// Maps t# registers to material texture bindings. Resource member order per
/// FUniformExpressionSet::CreateBufferStruct: texture+sampler pairs for 2D, cube, volume and
/// external expressions, page table textures per VT stack, physical SRV+sampler per virtual
/// texture, then the two shared world-group samplers.
fn texture_register_map(set: &ExpressionSet, material_slot: i64, srv_map: &[u32], texture_map: &[u32]) -> HashMap<i64, (i32, i32)> {
    let mut registers = HashMap::new();
    if material_slot < 0 {
        return registers;
    }
    let mut positions: Vec<Option<(i32, i32)>> = Vec::new();
    let pairs = |count: usize, slot: i32, positions: &mut Vec<Option<(i32, i32)>>| {
        for i in 0..count {
            positions.push((slot >= 0).then_some((slot, i as i32)));
            positions.push(None); // sampler
        }
    };
    pairs(set.textures_2d.len(), 0, &mut positions);
    pairs(set.textures_cube.len(), 1, &mut positions);
    pairs(set.textures_volume.len(), 3, &mut positions);
    pairs(set.textures_external.len(), -1, &mut positions);
    for &layers in &set.vt_stacks {
        positions.push(None); // PageTable0
        if layers > 4 {
            positions.push(None); // PageTable1
        }
    }
    for i in 0..set.textures_virtual {
        positions.push(Some((4, i as i32)));
        positions.push(None);
    }
    positions.push(None); // Wrap_WorldGroupSettings
    positions.push(None); // Clamp_WorldGroupSettings

    let mut map_entries = |map: &[u32]| {
        let slot = material_slot as usize;
        if slot >= map.len() {
            return;
        }
        let offset = map[slot] as usize;
        if offset == 0 || offset >= map.len() {
            return;
        }
        for &token in &map[offset..] {
            if token == u32::MAX || (token >> 24) as i64 != material_slot {
                break;
            }
            let resource = ((token >> 8) & 0xFFFF) as usize;
            let bind = (token & 0xFF) as i64;
            if let Some(Some(texture)) = positions.get(resource) {
                registers.insert(bind, *texture);
            }
        }
    };
    map_entries(texture_map);
    map_entries(srv_map); // virtual texture physical textures bind as SRVs
    registers
}

// ------------------------------------------------------------------ expression recovery

type Ref = (NodeId, i32);

#[derive(Clone, Default)]
struct State {
    registers: HashMap<(char, i64), [Option<Ref>; 4]>,
    order: Vec<(char, i64)>,
}

impl State {
    fn get_or_add(&mut self, key: (char, i64)) -> &mut [Option<Ref>; 4] {
        if !self.registers.contains_key(&key) {
            self.order.push(key);
        }
        self.registers.entry(key).or_insert([None; 4])
    }
}

const PASSIVE_OPCODES: [i32; 21] = [2, 3, 4, 5, 6, 7, 8, 9, 10, 19, 44, 58, 62, 63, 117, 118, 119, 120, 190, 207, 208];
const TWO_DEST_OPCODES: [i32; 5] = [38, 77, 78, 81, 142];

fn resource_operand_index(opcode: i32) -> i32 {
    match opcode {
        45 | 46 | 61 | 69..=74 | 108 | 109 | 110 | 126 => 2,
        111 | 121 => 1,
        127 | 128 => 3,
        _ => -1,
    }
}

fn coordinate_count(dimension: i32) -> usize {
    match dimension {
        1 | 2 => 1,
        3 | 4 => 2,
        5 | 6 => 3,
        7 => 2,
        8 | 9 => 3,
        10 => 4,
        _ => 2,
    }
}

fn arg_names(mnemonic: &str, count: usize) -> Vec<String> {
    match mnemonic {
        "movc" => vec!["Condition".into(), "A (non-zero)".into(), "B (zero)".into()],
        "mad" | "imad" | "umad" => vec!["A".into(), "B".into(), "C".into()],
        _ if count == 1 => vec!["X".into()],
        _ if count == 2 => vec!["A".into(), "B".into()],
        _ => (0..count).map(|i| format!("In {i}")).collect(),
    }
}

fn lane_name(i: usize) -> String {
    if i < 4 { "XYZW"[i..i + 1].to_string() } else { format!("In {i}") }
}

struct Builder<'a> {
    w: &'a mut Wiring,
    ctx: &'a Context,
    input_semantics: &'a HashMap<i64, String>,
    state: State,
    imm: HashMap<String, NodeId>,
    sources: HashMap<Source, NodeId>,
    foreign_cb: HashMap<(i64, i64), NodeId>,
    inputs: HashMap<i64, NodeId>,
    opaque: HashMap<String, NodeId>,
}

impl Builder<'_> {
    fn opaque(&mut self, reason: &str) -> NodeId {
        if let Some(&n) = self.opaque.get(reason) {
            return n;
        }
        let n = self.w.add(Node { op: "opaque".into(), detail: reason.into(), ..Default::default() });
        self.opaque.insert(reason.into(), n);
        n
    }

    /// "xyzw" lane letters ("rgba" through a sample's channel map); identity prefixes collapse
    /// to nothing unless the read lands in different lanes than it came from.
    fn swizzle(&self, node: NodeId, components: &[i32], dest: Option<&[i32]>) -> String {
        let n = self.w.node(node);
        if n.op == "cbrow" && matches!(n.source, Some(Source { kind: SourceKind::Scalar, .. })) {
            return String::new();
        }
        if n.op == "imm" && n.constants.as_ref().map_or(0, |c| c.len()) <= 1 {
            return String::new();
        }
        if matches!(n.op.as_str(), "dp2" | "dp3" | "dp4" | "phi" | "mask") {
            return String::new();
        }
        if let Some(map) = n.channel_map {
            let s: String = components.iter().map(|&c| b"rgba"[map[c.clamp(0, 3) as usize].clamp(0, 3) as usize] as char).collect();
            return if s == "rgba" { String::new() } else { s };
        }
        let letters: String = components.iter().map(|&c| b"xyzw"[c.clamp(0, 3) as usize] as char).collect();
        let lane_for_lane = match dest {
            Some(d) => d.len() == components.len() && components.iter().zip(d).all(|(a, b)| a == b),
            None => "xyzw".starts_with(&letters),
        };
        if lane_for_lane { String::new() } else { letters }
    }

    fn resolve(&mut self, op: &Operand, k: i32) -> Ref {
        let raw = op.swizzle[k.clamp(0, 3) as usize];
        match op.ty {
            0 => match self.state.registers.get(&('r', op.index0)).and_then(|c| c[raw as usize]) {
                Some(r) => r,
                None => (self.opaque("value of an unwritten register"), 0),
            },
            1 => {
                let leaf = match self.inputs.get(&op.index0) {
                    Some(&n) => n,
                    None => {
                        let detail = match self.input_semantics.get(&op.index0) {
                            Some(s) => format!("{s} (v{})", op.index0),
                            None => format!("v{}", op.index0),
                        };
                        let n = self.w.add(Node { op: "input".into(), detail, ..Default::default() });
                        self.inputs.insert(op.index0, n);
                        n
                    }
                };
                (leaf, raw)
            }
            3 => (self.opaque("indexable temp array (dynamic addressing)"), 0),
            4 => {
                let bits = op.immediates.clone().unwrap_or_default();
                let key = bits.iter().map(|b| b.to_string()).collect::<Vec<_>>().join(",");
                let leaf = match self.imm.get(&key) {
                    Some(&n) => n,
                    None => {
                        let constants = bits.iter().map(|&b| f32::from_bits(b)).collect();
                        let n = self.w.add(Node { op: "imm".into(), constants: Some(constants), ..Default::default() });
                        self.imm.insert(key, n);
                        n
                    }
                };
                (leaf, if bits.len() == 1 { 0 } else { raw })
            }
            8 => {
                if op.dynamic0 || op.dynamic1 || op.index1 < 0 {
                    return (self.opaque("dynamically indexed constant buffer"), 0);
                }
                let ctx = self.ctx;
                if op.index0 == ctx.material_slot {
                    let byte = op.index1 * 16 + raw as i64 * 4;
                    if byte >= ctx.vec_base && byte < ctx.scalar_base {
                        let index = (byte - ctx.vec_base) / 16;
                        if index < ctx.vec_count {
                            let s = Source { kind: SourceKind::Vector, index: index as i32, slot: -1 };
                            return (self.source_leaf(s), raw);
                        }
                    } else if byte >= ctx.scalar_base && byte < ctx.scalar_base + ctx.scalar_count * 4 {
                        let s = Source { kind: SourceKind::Scalar, index: ((byte - ctx.scalar_base) / 4) as i32, slot: -1 };
                        return (self.source_leaf(s), 0);
                    }
                }
                let key = (op.index0, op.index1);
                let leaf = match self.foreign_cb.get(&key) {
                    Some(&n) => n,
                    None => {
                        // Legacy shaders keep their uniform buffer names elsewhere; label by slot.
                        let detail = if op.index0 == ctx.material_slot {
                            format!("Material cb{}[{}] (virtual-texture constants)", op.index0, op.index1)
                        } else {
                            format!("cb{}[{}]", op.index0, op.index1)
                        };
                        let n = self.w.add(Node { op: "cbrow".into(), detail, ..Default::default() });
                        self.foreign_cb.insert(key, n);
                        n
                    }
                };
                (leaf, raw)
            }
            t => (self.opaque(&format!("operand type {t}")), 0),
        }
    }

    fn source_leaf(&mut self, s: Source) -> NodeId {
        if let Some(&n) = self.sources.get(&s) {
            return n;
        }
        let n = self.w.add(Node { op: "cbrow".into(), source: Some(s), ..Default::default() });
        self.sources.insert(s, n);
        n
    }

    fn make_arg(&mut self, op: &Operand, components: &[i32], name: &str) -> Arg {
        let refs: Vec<Ref> = components.iter().map(|&k| self.resolve(op, k)).collect();
        let (node, swizzle) = if refs.iter().all(|r| r.0 == refs[0].0) {
            let comps: Vec<i32> = refs.iter().map(|r| r.1).collect();
            (refs[0].0, self.swizzle(refs[0].0, &comps, Some(components)))
        } else {
            let args = refs
                .iter()
                .enumerate()
                .map(|(i, r)| Arg { node: r.0, swizzle: self.swizzle(r.0, &[r.1], Some(&[i as i32])), name: lane_name(i), ..Default::default() })
                .collect();
            (self.w.add(Node { op: "append".into(), args, ..Default::default() }), String::new())
        };
        Arg { node, swizzle, negate: op.neg, absolute: op.abs, name: name.into() }
    }

    /// Strong per-lane update; all lanes resolve before any is written (mov r0.xy, r0.yx).
    fn write_dest(&mut self, dest: &Operand, mut value: impl FnMut(&mut Self, i32) -> Ref) {
        if dest.ty != 0 && dest.ty != 2 {
            return;
        }
        let mut resolved = [None; 4];
        for c in 0..4 {
            if dest.mask & (1 << c) != 0 {
                resolved[c as usize] = Some(value(self, c));
            }
        }
        let kind = if dest.ty == 0 { 'r' } else { 'o' };
        let comps = self.state.get_or_add((kind, dest.index0));
        for c in 0..4 {
            if dest.mask & (1 << c) != 0 {
                comps[c] = resolved[c];
            }
        }
    }

    fn merge_branches(&mut self, then_state: &State, else_state: &State, condition: Ref, test_non_zero: bool) -> State {
        let mut merged = State::default();
        let mut cache: HashMap<(NodeId, i32, NodeId, i32), NodeId> = HashMap::new();
        let mut keys = then_state.order.clone();
        for k in &else_state.order {
            if !keys.contains(k) {
                keys.push(*k);
            }
        }
        for key in keys {
            let then_comps = then_state.registers.get(&key).copied();
            let else_comps = else_state.registers.get(&key).copied();
            let mut target = [None; 4];
            for c in 0..4 {
                let t = then_comps.and_then(|x| x[c]);
                let e = else_comps.and_then(|x| x[c]);
                target[c] = match (t, e) {
                    (None, e) => e,
                    (Some(t), None) => Some(t),
                    (Some(t), Some(e)) if t == e => Some(t),
                    (Some(t), Some(e)) => {
                        let ck = (t.0, t.1, e.0, e.1);
                        let phi = match cache.get(&ck) {
                            Some(&p) => p,
                            None => {
                                let args = vec![
                                    Arg {
                                        node: condition.0,
                                        swizzle: self.swizzle(condition.0, &[condition.1], None),
                                        name: if test_non_zero { "Condition (≠0 → Then)" } else { "Condition (=0 → Then)" }.into(),
                                        ..Default::default()
                                    },
                                    Arg { node: t.0, swizzle: self.swizzle(t.0, &[t.1], None), name: "Then".into(), ..Default::default() },
                                    Arg { node: e.0, swizzle: self.swizzle(e.0, &[e.1], None), name: "Else".into(), ..Default::default() },
                                ];
                                let detail = if test_non_zero { "if_nz" } else { "if_z" };
                                let p = self.w.add(Node { op: "phi".into(), detail: detail.into(), args, ..Default::default() });
                                cache.insert(ck, p);
                                p
                            }
                        };
                        Some((phi, 0))
                    }
                };
            }
            *merged.get_or_add(key) = target;
        }
        merged
    }

    /// Loop and switch bodies run a data-dependent number of times: every value they changed
    /// is only known at run time, so it degrades to an opaque leaf.
    fn opaque_changed(&mut self, entry: &State, reason: &str) {
        let opaque = self.opaque(reason);
        for key in self.state.order.clone() {
            let before = entry.registers.get(&key).copied();
            let comps = self.state.registers.get_mut(&key).unwrap();
            for c in 0..4 {
                let Some(now) = comps[c] else { continue };
                if before.and_then(|b| b[c]) == Some(now) {
                    continue;
                }
                comps[c] = Some((opaque, 0));
            }
        }
    }

    fn apply(&mut self, ins: &Instruction, resource_dimensions: &HashMap<i64, i32>) {
        let opcode = ins.opcode;
        let mnemonic = opcode_name(opcode);
        let dest_count = if TWO_DEST_OPCODES.contains(&opcode) { 2 } else { 1 };
        if ins.operands.len() <= dest_count {
            return;
        }
        let resource_index = resource_operand_index(opcode);
        if resource_index >= 0 && (resource_index as usize) < ins.operands.len() {
            let resource = &ins.operands[resource_index as usize];
            let mut node = Node { op: "sample".into(), detail: mnemonic.clone(), saturate: ins.saturate, ..Default::default() };
            match (resource.ty == 7 && !resource.dynamic0 && resource.index0 >= 0)
                .then(|| self.ctx.texture_by_register.get(&resource.index0))
                .flatten()
            {
                Some(&(slot, index)) => node.source = Some(Source { kind: SourceKind::Texture, index, slot }),
                None => {
                    let reg = if resource.ty == 7 { resource.index0.to_string() } else { "?".into() };
                    node.detail = format!("{mnemonic} — t{reg} (engine resource)");
                }
            }
            node.channel_map = Some(if matches!(opcode, 109 | 126 | 127 | 128) { [resource.swizzle[0]; 4] } else { resource.swizzle });
            let coords = if resource.ty == 7 && !resource.dynamic0 {
                resource_dimensions.get(&resource.index0).map_or(2, |&d| coordinate_count(d))
            } else {
                2
            };
            let mut extra = 0;
            for s in dest_count..ins.operands.len() {
                if s as i32 == resource_index || ins.operands[s].ty == 6 {
                    continue; // sampler carries no value
                }
                let is_coordinate = extra == 0;
                let name = if is_coordinate {
                    "UVs".to_string()
                } else {
                    match opcode {
                        72 => "Level".into(),
                        74 => "Bias".into(),
                        70 | 71 | 126 | 128 => "Compare".into(),
                        73 => if extra == 1 { "Gradient X" } else { "Gradient Y" }.into(),
                        _ => format!("In {extra}"),
                    }
                };
                let lanes: Vec<i32> = (0..if is_coordinate { coords } else { 1 } as i32).collect();
                let arg = self.make_arg(&ins.operands[s], &lanes, &name);
                node.args.push(arg);
                extra += 1;
            }
            let id = self.w.add(node);
            self.write_dest(&ins.operands[0], |_, c| (id, c));
            return;
        }

        if matches!(opcode, 15..=17) {
            // dp2/dp3/dp4 collapse to one scalar
            let lanes: Vec<i32> = (0..opcode - 13).collect();
            let mut node = Node { op: mnemonic, saturate: ins.saturate, ..Default::default() };
            node.args.push(self.make_arg(&ins.operands[dest_count], &lanes, "A"));
            if ins.operands.len() > dest_count + 1 {
                node.args.push(self.make_arg(&ins.operands[dest_count + 1], &lanes, "B"));
            }
            let id = self.w.add(node);
            self.write_dest(&ins.operands[0], |_, _| (id, 0));
            return;
        }

        if opcode == 54 && !ins.saturate && !ins.operands[1].neg && !ins.operands[1].abs {
            // a plain mov computes nothing: alias the source lanes
            let source = ins.operands[1].clone();
            self.write_dest(&ins.operands[0], |b, c| b.resolve(&source, c));
            return;
        }

        if dest_count == 2 {
            let (first, second) = match opcode {
                77 => ("sin".to_string(), "cos".to_string()),
                38 => ("imul_hi".into(), "imul".into()),
                81 => ("umul_hi".into(), "umul".into()),
                78 => ("udiv".into(), "udiv_rem".into()),
                _ => (mnemonic.clone(), format!("{mnemonic}_2")),
            };
            for d in 0..2 {
                let destination = &ins.operands[d];
                if destination.ty == 13 {
                    continue; // null dest
                }
                let lanes = masked(destination);
                if lanes.is_empty() {
                    continue;
                }
                let op = if d == 0 { first.clone() } else { second.clone() };
                let names = arg_names(&op, ins.operands.len() - 2);
                let mut node = Node { op, saturate: ins.saturate, lanes: Some(lanes.clone()), ..Default::default() };
                for s in 2..ins.operands.len() {
                    node.args.push(self.make_arg(&ins.operands[s], &lanes, &names[s - 2]));
                }
                let id = self.w.add(node);
                self.write_dest(destination, |_, c| (id, c));
            }
            return;
        }

        let destination = &ins.operands[0];
        let lanes = masked(destination);
        if lanes.is_empty() {
            return;
        }
        let names = arg_names(&mnemonic, ins.operands.len() - 1);
        let mut node = Node { op: mnemonic, saturate: ins.saturate, lanes: Some(lanes.clone()), ..Default::default() };
        for s in 1..ins.operands.len() {
            node.args.push(self.make_arg(&ins.operands[s], &lanes, &names[s - 1]));
        }
        let id = self.w.add(node);
        self.write_dest(destination, |_, c| (id, c));
    }

    fn wrap(&mut self, refs: &[Ref]) -> NodeId {
        if refs.iter().all(|r| r.0 == refs[0].0) {
            let comps: Vec<i32> = refs.iter().map(|r| r.1).collect();
            let letters = self.swizzle(refs[0].0, &comps, None);
            if letters.is_empty() {
                return refs[0].0;
            }
            let arg = Arg { node: refs[0].0, swizzle: letters.clone(), name: "In".into(), ..Default::default() };
            return self.w.add(Node { op: "mask".into(), detail: letters, args: vec![arg], ..Default::default() });
        }
        let args = refs
            .iter()
            .enumerate()
            .map(|(i, r)| Arg { node: r.0, swizzle: self.swizzle(r.0, &[r.1], None), name: lane_name(i), ..Default::default() })
            .collect();
        self.w.add(Node { op: "append".into(), args, ..Default::default() })
    }
}

fn masked(dest: &Operand) -> Vec<i32> {
    (0..4).filter(|c| dest.mask & (1 << c) != 0).collect()
}

struct Frame {
    is_if: bool,
    entry: State,
    then_exit: Option<State>,
    condition: Ref,
    test_non_zero: bool,
}

fn build_pin_expressions(decoded: &Decoded, ctx: &Context, container: &Container, uses_gbuffer: bool, stage: bool, w: &mut Wiring) {
    let mut b = Builder {
        w,
        ctx,
        input_semantics: &container.input_semantics,
        state: State::default(),
        imm: HashMap::new(),
        sources: HashMap::new(),
        foreign_cb: HashMap::new(),
        inputs: HashMap::new(),
        opaque: HashMap::new(),
    };
    let mut discard: Vec<Ref> = Vec::new();
    let mut frames: Vec<Frame> = Vec::new();
    for ins in &decoded.instructions {
        match ins.opcode {
            31 => {
                let condition = match ins.operands.first() {
                    Some(op) => b.resolve(op, 0),
                    None => (b.opaque("missing branch condition"), 0),
                };
                frames.push(Frame { is_if: true, entry: b.state.clone(), then_exit: None, condition, test_non_zero: ins.test_non_zero });
                continue;
            }
            48 | 76 => {
                frames.push(Frame { is_if: false, entry: b.state.clone(), then_exit: None, condition: (0, 0), test_non_zero: false });
                continue;
            }
            18 => {
                if frames.last().is_some_and(|f| f.is_if) {
                    let mut f = frames.pop().unwrap();
                    let then_exit = std::mem::replace(&mut b.state, f.entry.clone());
                    f.then_exit = Some(then_exit);
                    frames.push(f);
                }
                continue;
            }
            21 => {
                if frames.last().is_some_and(|f| f.is_if) {
                    let f = frames.pop().unwrap();
                    let current = std::mem::take(&mut b.state);
                    let (then_state, else_state) = match f.then_exit {
                        Some(t) => (t, current),
                        None => (current, f.entry),
                    };
                    b.state = b.merge_branches(&then_state, &else_state, f.condition, f.test_non_zero);
                }
                continue;
            }
            22 | 23 => {
                if frames.last().is_some_and(|f| !f.is_if) {
                    let f = frames.pop().unwrap();
                    b.opaque_changed(&f.entry, "computed inside a loop/switch (data-dependent iteration)");
                }
                continue;
            }
            OPCODE_DISCARD => {
                if let Some(op) = ins.operands.first() {
                    let r = b.resolve(op, 0);
                    discard.push(r);
                }
                continue;
            }
            _ => {}
        }
        if matches!(ins.opcode, 165 | 167) && ins.operands.len() > 1 {
            // raw/structured buffer loads read GPU runtime data, never a material value
            let resource = ins.operands.last().unwrap();
            let register = if resource.ty == 7 && !resource.dynamic0 && resource.index0 >= 0 { format!(" t{}", resource.index0) } else { String::new() };
            let kind = if ins.opcode == 167 { "structured" } else { "raw" };
            let loaded = b.opaque(&format!("value read from {kind} buffer{register} (GPU runtime data — engine buffer, not a material value)"));
            b.write_dest(&ins.operands[0], |_, _| (loaded, 0));
            continue;
        }
        if PASSIVE_OPCODES.contains(&ins.opcode) || (164..=189).contains(&ins.opcode) {
            continue;
        }
        b.apply(ins, &decoded.resource_dimensions);
    }

    // a vertex shader: every output component as it was last written
    if stage {
        for (register, semantic) in &container.outputs {
            let Some(comps) = b.state.registers.get(&('o', *register)).copied() else { continue };
            for (c, r) in comps.iter().enumerate() {
                if let Some(r) = r {
                    b.w.stage_outputs.push((semantic.clone(), c as i32, r.0, r.1));
                }
            }
        }
        return;
    }

    // pin roots over the GBuffer (or forward) render targets
    let target_to_reg: HashMap<i32, i64> = container.output_reg_to_target.iter().map(|&(r, t)| (t, r)).collect();
    let root = |b: &mut Builder, pin: &str, target: i32, mask: i32| {
        let Some(&register) = target_to_reg.get(&target) else { return };
        let Some(comps) = b.state.registers.get(&('o', register)).copied() else { return };
        let refs: Vec<Ref> = (0..4).filter(|c| mask & (1 << c) != 0).filter_map(|c| comps[c as usize]).collect();
        if refs.is_empty() {
            return;
        }
        let id = b.wrap(&refs);
        b.w.set_pin(pin, id);
    };
    if uses_gbuffer {
        root(&mut b, "Normal", 1, 0b0111);
        root(&mut b, "Metallic", 2, 0b0001);
        root(&mut b, "Specular", 2, 0b0010);
        root(&mut b, "Roughness", 2, 0b0100);
        root(&mut b, "Base Color", 3, 0b0111);
        root(&mut b, "Ambient Occlusion", 3, 0b1000);
        root(&mut b, "Emissive Color", 0, 0b0111);
    } else {
        root(&mut b, "Emissive Color", 0, 0b0111);
        root(&mut b, "Opacity", 0, 0b1000);
    }
    if discard.len() == 1 {
        let id = b.wrap(&[discard[0]]);
        b.w.set_pin("Opacity Mask", id);
    } else if discard.len() > 1 {
        let args = discard
            .iter()
            .enumerate()
            .map(|(i, r)| Arg { node: r.0, swizzle: b.swizzle(r.0, &[r.1], None), name: format!("In {i}"), ..Default::default() })
            .collect();
        let id = b.w.add(Node { op: "discard".into(), detail: "any condition discards the pixel".into(), args, ..Default::default() });
        b.w.set_pin("Opacity Mask", id);
    }
}

fn opcode_name(opcode: i32) -> String {
    let name = match opcode {
        0 => "add", 1 => "and", 2 => "break", 3 => "breakc", 4 => "call", 5 => "callc",
        6 => "case", 7 => "continue", 8 => "continuec", 9 => "cut", 10 => "default",
        11 => "deriv_rtx", 12 => "deriv_rty", 13 => "discard", 14 => "div", 15 => "dp2",
        16 => "dp3", 17 => "dp4", 18 => "else", 19 => "emit", 20 => "emitthencut",
        21 => "endif", 22 => "endloop", 23 => "endswitch", 24 => "eq", 25 => "exp",
        26 => "frc", 27 => "ftoi", 28 => "ftou", 29 => "ge", 30 => "iadd", 31 => "if",
        32 => "ieq", 33 => "ige", 34 => "ilt", 35 => "imad", 36 => "imax", 37 => "imin",
        38 => "imul", 39 => "ine", 40 => "ineg", 41 => "ishl", 42 => "ishr", 43 => "itof",
        44 => "label", 45 => "ld", 46 => "ld_ms", 47 => "log", 48 => "loop", 49 => "lt",
        50 => "mad", 51 => "min", 52 => "max", 54 => "mov", 55 => "movc", 56 => "mul",
        57 => "ne", 58 => "nop", 59 => "not", 60 => "or", 61 => "resinfo", 62 => "ret",
        63 => "retc", 64 => "round_ne", 65 => "round_ni", 66 => "round_pi", 67 => "round_z",
        68 => "rsq", 69 => "sample", 70 => "sample_c", 71 => "sample_c_lz", 72 => "sample_l",
        73 => "sample_d", 74 => "sample_b", 75 => "sqrt", 76 => "switch", 77 => "sincos",
        78 => "udiv", 79 => "ult", 80 => "uge", 81 => "umul", 82 => "umad", 83 => "umax",
        84 => "umin", 85 => "ushr", 86 => "utof", 87 => "xor",
        108 => "lod", 109 => "gather4", 110 => "sample_pos", 111 => "sample_info",
        121 => "bufinfo", 122 => "deriv_rtx_coarse", 123 => "deriv_rtx_fine",
        124 => "deriv_rty_coarse", 125 => "deriv_rty_fine", 126 => "gather4_c",
        127 => "gather4_po", 128 => "gather4_po_c", 129 => "rcp", 130 => "f32tof16",
        131 => "f16tof32", 132 => "uaddc", 133 => "usubb", 134 => "countbits",
        135 => "firstbit_hi", 136 => "firstbit_lo", 137 => "firstbit_shi", 138 => "ubfe",
        139 => "ibfe", 140 => "bfi", 141 => "bfrev", 142 => "swapc",
        163 => "ld_uav_typed", 165 => "ld_raw", 167 => "ld_structured",
        _ => return format!("op{opcode}"),
    };
    name.to_string()
}
