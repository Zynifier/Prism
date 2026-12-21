//! Reads the inline shader maps a cooked pre-4.25 material keeps, straight from its package bytes.
//!
//! CUE4Parse does not read them before UE 4.25, so this works on the raw file (header and exports
//! back to back, in which every offset the cooker wrote is absolute). Each map is found by its
//! FriendlyName FString followed by a uniform expression set, and checked by the
//! "Compiling <name>:" DebugDescription that ends its compilation output. Then the shaders are
//! walked: every shader starts with its type name and the absolute offset of its end, so a shader
//! whose fields are not all understood is still skipped exactly. Of each shader this keeps what
//! the pixel shader analysis needs: the material uniform buffer slot (the first field
//! FMaterialShader writes) and the code (FShaderResource, the last thing the shader writes;
//! zlib-compressed when its stored size differs from the uncompressed one).
//!
//! Layout notes (UE 4.16; later 4.x builds are tried with the variants below):
//! FUniformExpressionSet: vectors, scalars, 2D textures, cube textures, parameter collections,
//! four per-frame arrays; 4.17+ insert external textures, 4.20+ volume textures. Expression nodes
//! are an FName type followed by their fields; constants carry a value-type byte and folded math
//! and length a value-type uint32.

use std::io::Read;

#[allow(dead_code)] // every serialized field is read, not all are used yet
#[derive(Clone, Debug, Default)]
pub struct ShaderMap {
    pub shader_platform: i32,
    pub friendly_name: String,
    pub debug_description: String,
    pub set: ExpressionSet,
    /// Material (non-mesh) shaders followed by every mesh shader map's shaders.
    pub shaders: Vec<Shader>,
}

#[derive(Clone, Debug, Default)]
pub struct ExpressionSet {
    pub vectors: Vec<Expr>,
    pub scalars: Vec<Expr>,
    pub textures_2d: Vec<Expr>,
    pub textures_cube: Vec<Expr>,
    pub textures_volume: Vec<Expr>,
    pub textures_external: Vec<Expr>,
    /// Not written before 4.23; always empty here, kept for the constant buffer layout.
    pub textures_virtual: usize,
    pub vt_stacks: Vec<u32>,
    pub parameter_collections: usize,
}

/// One node of a uniform expression tree. `type_name` is the engine class name.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Expr {
    pub type_name: String,
    /// Sub-expressions with their slot names ("X", "A", "B", "Input", "Min", "Max", "Texture").
    pub operands: Vec<(String, Expr)>,
    pub parameter_name: Option<String>,
    pub constant: Option<[f32; 4]>,
    pub scalar_default: Option<f32>,
    pub vector_default: Option<[f32; 4]>,
    pub texture_index: i32,
    pub sampler_source: i32,
    pub op_name: Option<String>,
    /// Swizzle components (0..3) of a ComponentSwizzle node.
    pub swizzle: Vec<i32>,
    /// Component count of A in an AppendVector node.
    pub num_components_a: i32,
    /// TextureProperty: "TextureSize" or "TexelSize".
    pub property: Option<String>,
}

impl Expr {
    pub fn operand(&self, slot: &str) -> Option<&Expr> {
        self.operands.iter().find(|(s, _)| s == slot).map(|(_, e)| e)
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct UniformBuffer {
    pub base_index: u16,
    pub bound: bool,
}

#[derive(Clone, Debug, Default)]
pub struct Shader {
    pub type_name: String,
    pub vertex_factory: String,
    /// The Material uniform buffer, when the shader's front matter read.
    pub material_buffer: Option<UniformBuffer>,
    pub frequency: u32,
    pub resource: Option<ShaderResource>,
}

#[allow(dead_code)]
#[derive(Clone, Debug, Default)]
pub struct ShaderResource {
    pub specific_type: String,
    pub frequency: u32,
    pub platform: u32,
    pub output_hash: [u8; 20],
    pub instructions: u32,
    pub code: Vec<u8>,
}

#[derive(Clone, Copy, PartialEq, PartialOrd, Debug)]
enum SetLayout {
    UE416,
    UE417,
    UE420,
}

type R<T> = Result<T, String>;

struct Cursor<'a> {
    data: &'a [u8],
    names: &'a [String],
    pos: usize,
}

impl<'a> Cursor<'a> {
    fn has(&self, n: usize) -> bool {
        self.pos + n <= self.data.len()
    }
    fn need(&self, n: usize) -> R<()> {
        if self.has(n) { Ok(()) } else { Err("read past the end".into()) }
    }
    fn i32(&mut self) -> R<i32> {
        self.need(4)?;
        let v = i32::from_le_bytes(self.data[self.pos..self.pos + 4].try_into().unwrap());
        self.pos += 4;
        Ok(v)
    }
    fn u32(&mut self) -> R<u32> {
        Ok(self.i32()? as u32)
    }
    fn u16(&mut self) -> R<u16> {
        self.need(2)?;
        let v = u16::from_le_bytes([self.data[self.pos], self.data[self.pos + 1]]);
        self.pos += 2;
        Ok(v)
    }
    fn u8(&mut self) -> R<u8> {
        self.need(1)?;
        self.pos += 1;
        Ok(self.data[self.pos - 1])
    }
    fn f32(&mut self) -> R<f32> {
        Ok(f32::from_bits(self.u32()?))
    }
    fn bool(&mut self) -> R<bool> {
        match self.u32()? {
            0 => Ok(false),
            1 => Ok(true),
            v => Err(format!("invalid bool {v}")),
        }
    }
    fn name(&mut self) -> R<String> {
        let index = self.i32()?;
        let number = self.i32()?;
        if index < 0 || index as usize >= self.names.len() || !(0..=1 << 20).contains(&number) {
            return Err(format!("invalid name {index}"));
        }
        let base = &self.names[index as usize];
        Ok(if number == 0 { base.clone() } else { format!("{base}_{}", number - 1) })
    }
    fn color(&mut self) -> R<[f32; 4]> {
        Ok([self.f32()?, self.f32()?, self.f32()?, self.f32()?])
    }
    fn guid(&mut self) -> R<()> {
        self.need(16)?;
        self.pos += 16;
        Ok(())
    }
    fn fstring(&mut self) -> R<String> {
        let len = self.i32()?;
        if len == 0 {
            return Ok(String::new());
        }
        if len > 0 {
            let len = len as usize;
            if len > 1 << 20 {
                return Err("string too long".into());
            }
            self.need(len)?;
            let s: String = self.data[self.pos..self.pos + len - 1].iter().map(|&b| b as char).collect();
            self.pos += len;
            return Ok(s);
        }
        let chars = (-(len as i64)) as usize;
        if chars > 1 << 20 {
            return Err("string too long".into());
        }
        self.need(chars * 2)?;
        let units: Vec<u16> = self.data[self.pos..self.pos + (chars - 1) * 2]
            .chunks_exact(2)
            .map(|c| u16::from_le_bytes([c[0], c[1]]))
            .collect();
        self.pos += chars * 2;
        Ok(String::from_utf16_lossy(&units))
    }
}

fn find(hay: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if needle.is_empty() || from >= hay.len() {
        return None;
    }
    hay[from..].windows(needle.len()).position(|w| w == needle).map(|i| i + from)
}

fn latin1(s: &str) -> Vec<u8> {
    s.chars().map(|c| if (c as u32) < 256 { c as u8 } else { b'?' }).collect()
}

fn le_i32(d: &[u8], at: usize) -> i32 {
    i32::from_le_bytes(d[at..at + 4].try_into().unwrap())
}

/// Every inline shader map of the material `friendly_name` in `file` (the package header and its
/// exports back to back, as stored). Maps that fail to read are left out; why goes to `log`.
pub fn read_all(file: &[u8], names: &[String], friendly_name: &str, log: &mut Vec<String>) -> Vec<ShaderMap> {
    let mut result = Vec::new();
    let name_bytes = latin1(friendly_name);
    let mut needle = ((name_bytes.len() + 1) as i32).to_le_bytes().to_vec();
    needle.extend_from_slice(&name_bytes);
    needle.push(0);
    let mut anchor = b"Compiling ".to_vec();
    anchor.extend_from_slice(&name_bytes);
    anchor.extend_from_slice(b": ");

    let mut at = 0;
    while let Some(start) = find(file, &needle, at) {
        at = start + needle.len();
        let mut c = Cursor { data: file, names, pos: start + needle.len() };
        if !looks_like_set(&mut c) {
            continue;
        }
        for layout in [SetLayout::UE416, SetLayout::UE417, SetLayout::UE420] {
            c.pos = start + needle.len();
            let attempt = (|| -> R<Option<ShaderMap>> {
                let set = read_set(&mut c, layout)?;
                if !skip_to_anchor(&mut c, &anchor) {
                    return Ok(None);
                }
                let mut map = ShaderMap {
                    friendly_name: friendly_name.to_string(),
                    shader_platform: if start >= 4 { le_i32(file, start - 4) } else { -1 },
                    set,
                    ..Default::default()
                };
                map.debug_description = c.fstring()?;
                read_shaders(&mut c, &mut map, log)?;
                Ok(Some(map))
            })();
            match attempt {
                Ok(Some(map)) => {
                    result.push(map);
                    at = at.max(c.pos);
                    break;
                }
                Ok(None) => {}
                Err(e) => log.push(format!("{friendly_name} @{start} ({layout:?}): {e}")),
            }
        }
    }
    result
}

fn looks_like_set(c: &mut Cursor) -> bool {
    if !c.has(12) {
        return false;
    }
    let save = c.pos;
    let ok = (|| -> R<bool> {
        let count = c.i32()?;
        if !(0..=4096).contains(&count) {
            return Ok(false);
        }
        if count == 0 {
            return Ok(true);
        }
        Ok(c.name()?.starts_with("FMaterialUniformExpression"))
    })()
    .unwrap_or(false);
    c.pos = save;
    ok
}

fn read_set(c: &mut Cursor, layout: SetLayout) -> R<ExpressionSet> {
    let mut set = ExpressionSet {
        vectors: read_expressions(c)?,
        scalars: read_expressions(c)?,
        textures_2d: read_expressions(c)?,
        textures_cube: read_expressions(c)?,
        ..Default::default()
    };
    if layout >= SetLayout::UE420 {
        set.textures_volume = read_expressions(c)?;
    }
    if layout >= SetLayout::UE417 {
        set.textures_external = read_expressions(c)?;
    }
    let collections = c.i32()?;
    if !(0..=64).contains(&collections) {
        return Err(format!("{collections} parameter collections"));
    }
    for _ in 0..collections {
        c.guid()?;
    }
    set.parameter_collections = collections as usize;
    if layout < SetLayout::UE420 {
        for _ in 0..4 {
            read_expressions(c)?; // per-frame (previous) scalar/vector expressions
        }
    }
    Ok(set)
}

fn read_expressions(c: &mut Cursor) -> R<Vec<Expr>> {
    let count = c.i32()?;
    if !(0..=4096).contains(&count) {
        return Err(format!("{count} uniform expressions"));
    }
    (0..count).map(|_| read_expression(c, 0)).collect()
}

const FOLDED_MATH_OPS: [&str; 6] = ["Add", "Sub", "Mul", "Div", "Dot", "Cross"];
const TRIG_MATH_OPS: [&str; 7] = ["Sin", "Cos", "Tan", "Asin", "Acos", "Atan", "Atan2"];

fn read_expression(c: &mut Cursor, depth: usize) -> R<Expr> {
    if depth > 256 {
        return Err("expression tree too deep".into());
    }
    let mut e = Expr { type_name: c.name()?, texture_index: -1, sampler_source: -1, ..Default::default() };
    macro_rules! child {
        ($slot:expr) => {{
            let sub = read_expression(c, depth + 1)?;
            e.operands.push(($slot.to_string(), sub));
        }};
    }
    macro_rules! op {
        ($name:expr) => {
            e.op_name = Some($name.to_string())
        };
    }
    match e.type_name.as_str() {
        "FMaterialUniformExpressionConstant" => {
            e.constant = Some(c.color()?);
            c.u8()?; // value type
        }
        "FMaterialUniformExpressionTime" => op!("Time"),
        "FMaterialUniformExpressionRealTime" => op!("RealTime"),
        "FMaterialUniformExpressionVectorParameter" => {
            e.parameter_name = Some(c.name()?);
            e.vector_default = Some(c.color()?);
        }
        "FMaterialUniformExpressionScalarParameter" => {
            e.parameter_name = Some(c.name()?);
            e.scalar_default = Some(c.f32()?);
        }
        "FMaterialUniformExpressionTexture" | "FMaterialUniformExpressionFlipBookTextureParameter" => {
            e.texture_index = c.i32()?;
            e.sampler_source = c.i32()?;
        }
        "FMaterialUniformExpressionTextureParameter" => {
            e.parameter_name = Some(c.name()?);
            e.texture_index = c.i32()?;
            e.sampler_source = c.i32()?;
        }
        "FMaterialUniformExpressionExternalTexture" => {
            e.texture_index = c.i32()?;
            c.guid()?;
        }
        "FMaterialUniformExpressionExternalTextureParameter" => {
            e.parameter_name = Some(c.name()?);
            e.texture_index = c.i32()?;
            c.guid()?;
        }
        "FMaterialUniformExpressionSine" => {
            child!("X");
            op!(if c.bool()? { "Cos" } else { "Sin" });
        }
        "FMaterialUniformExpressionTrigMath" => {
            child!("X");
            child!("Y");
            let o = c.u8()? as usize;
            e.op_name = Some(TRIG_MATH_OPS.get(o).map_or(format!("Trig{o}"), |s| s.to_string()));
        }
        "FMaterialUniformExpressionSquareRoot" => {
            op!("Sqrt");
            child!("X");
        }
        "FMaterialUniformExpressionLength" => {
            op!("Length");
            child!("X");
            c.u32()?; // value type
        }
        "FMaterialUniformExpressionLogarithm2" => {
            op!("Log2");
            child!("X");
        }
        "FMaterialUniformExpressionLogarithm10" => {
            op!("Log10");
            child!("X");
        }
        "FMaterialUniformExpressionFoldedMath" => {
            child!("A");
            child!("B");
            let o = c.u8()? as usize;
            e.op_name = Some(FOLDED_MATH_OPS.get(o).map_or(format!("Math{o}"), |s| s.to_string()));
            c.u32()?; // value type
        }
        "FMaterialUniformExpressionPeriodic" => {
            op!("Periodic");
            child!("X");
        }
        "FMaterialUniformExpressionAppendVector" => {
            op!("Append");
            child!("A");
            child!("B");
            e.num_components_a = c.u32()? as i32;
        }
        "FMaterialUniformExpressionMin" => {
            op!("Min");
            child!("A");
            child!("B");
        }
        "FMaterialUniformExpressionMax" => {
            op!("Max");
            child!("A");
            child!("B");
        }
        "FMaterialUniformExpressionClamp" => {
            op!("Clamp");
            child!("Input");
            child!("Min");
            child!("Max");
        }
        "FMaterialUniformExpressionSaturate" => {
            op!("Saturate");
            child!("Input");
        }
        "FMaterialUniformExpressionComponentSwizzle" => {
            op!("Swizzle");
            child!("X");
            for _ in 0..4 {
                let v = c.u8()? as i8;
                if (0..4).contains(&v) {
                    e.swizzle.push(v as i32);
                }
            }
            c.u8()?; // number of elements
        }
        "FMaterialUniformExpressionFloor" => {
            op!("Floor");
            child!("X");
        }
        "FMaterialUniformExpressionCeil" => {
            op!("Ceil");
            child!("X");
        }
        "FMaterialUniformExpressionRound" => {
            op!("Round");
            child!("X");
        }
        "FMaterialUniformExpressionTruncate" => {
            op!("Truncate");
            child!("X");
        }
        "FMaterialUniformExpressionSign" => {
            op!("Sign");
            child!("X");
        }
        "FMaterialUniformExpressionFrac" => {
            op!("Frac");
            child!("X");
        }
        "FMaterialUniformExpressionFmod" => {
            op!("Fmod");
            child!("A");
            child!("B");
        }
        "FMaterialUniformExpressionAbs" => {
            op!("Abs");
            child!("X");
        }
        "FMaterialUniformExpressionTextureProperty" => {
            op!("TextureProperty");
            child!("Texture");
            let p = c.u8()? as i8;
            e.property = Some(if p == 0 { "TextureSize" } else { "TexelSize" }.to_string());
        }
        other => return Err(format!("unknown uniform expression {other}")),
    }
    Ok(e)
}

/// Moves to the DebugDescription FString ("Compiling name: ...") within the compilation flags
/// that follow the set.
fn skip_to_anchor(c: &mut Cursor, anchor: &[u8]) -> bool {
    let start = c.pos;
    for offset in (0..=256).step_by(4) {
        let p = start + offset;
        if p + 4 + anchor.len() > c.data.len() {
            return false;
        }
        let len = le_i32(c.data, p);
        if len <= anchor.len() as i32 || p + 4 + len as usize > c.data.len() {
            continue;
        }
        if &c.data[p + 4..p + 4 + anchor.len()] != anchor {
            continue;
        }
        c.pos = p;
        return true;
    }
    false
}

fn read_shaders(c: &mut Cursor, map: &mut ShaderMap, log: &mut Vec<String>) -> R<()> {
    map.shaders = read_inline(c, log)?;
    let mesh_maps = c.i32()?;
    if !(0..=256).contains(&mesh_maps) {
        return Err(format!("{mesh_maps} mesh shader maps"));
    }
    for _ in 0..mesh_maps {
        let vf = c.name()?;
        for mut s in read_inline(c, log)? {
            s.vertex_factory = vf.clone();
            map.shaders.push(s);
        }
    }
    Ok(())
}

/// TShaderMap::SerializeInline: the shaders, then pipelines of shaders.
fn read_inline(c: &mut Cursor, log: &mut Vec<String>) -> R<Vec<Shader>> {
    let count = c.i32()?;
    if !(0..=4096).contains(&count) {
        return Err(format!("{count} shaders"));
    }
    let mut shaders = Vec::with_capacity(count as usize);
    for _ in 0..count {
        shaders.push(read_shader(c, log)?);
    }
    let pipelines = c.i32()?;
    if !(0..=1024).contains(&pipelines) {
        return Err(format!("{pipelines} shader pipelines"));
    }
    for _ in 0..pipelines {
        c.name()?; // pipeline type
        let stages = c.i32()?;
        if !(0..=8).contains(&stages) {
            return Err(format!("{stages} pipeline stages"));
        }
        for _ in 0..stages {
            shaders.push(read_shader(c, log)?);
        }
    }
    Ok(shaders)
}

fn read_shader(c: &mut Cursor, log: &mut Vec<String>) -> R<Shader> {
    let start = c.pos;
    let type_name = c.name()?;
    let end = c.i32()?;
    if end <= c.pos as i32 || end as usize > c.data.len() {
        return Err(format!("{type_name}: end offset {end} out of range"));
    }
    let end = end as usize;
    let mut shader = Shader { type_name, ..Default::default() };
    let front = (|| -> R<()> {
        // FMaterialShader::Serialize writes the material uniform buffer parameter first.
        let base_index = c.u16()?;
        let bound = c.bool()?;
        shader.material_buffer = Some(UniformBuffer { base_index, bound });
        shader.resource = find_resource(c.data, c.names, c.pos, end)?;
        if let Some(r) = &shader.resource {
            shader.frequency = r.frequency;
        }
        Ok(())
    })();
    if let Err(e) = front {
        log.push(format!("{} @{start}: {e}", shader.type_name));
    }
    c.pos = end;
    Ok(shader)
}

/// FShaderResource ends the shader: SpecificType name, target, code, output hash, instruction
/// and sampler counts and the uncompressed size. Found by the code length that makes it end
/// exactly at the shader's end.
fn find_resource(d: &[u8], names: &[String], from: usize, end: usize) -> R<Option<ShaderResource>> {
    const TRAILER: usize = 20 + 4 + 4 + 4;
    let Some(last) = end.checked_sub(TRAILER + 20) else { return Ok(None) };
    let mut p = last as isize;
    while p >= from as isize {
        let at = p as usize;
        p -= 1;
        let code_len = le_i32(d, at + 16);
        if code_len <= 0 || at + 20 + code_len as usize + TRAILER != end {
            continue;
        }
        let name_index = le_i32(d, at);
        let number = le_i32(d, at + 4);
        let frequency = le_i32(d, at + 8) as u32;
        let platform = le_i32(d, at + 12) as u32;
        if name_index < 0 || name_index as usize >= names.len() || number != 0 || frequency > 8 || platform > 64 {
            continue;
        }
        let code_len = code_len as usize;
        let mut code = d[at + 20..at + 20 + code_len].to_vec();
        let trailer = at + 20 + code_len;
        let output_hash: [u8; 20] = d[trailer..trailer + 20].try_into().unwrap();
        let instructions = le_i32(d, trailer + 20) as u32;
        let uncompressed = le_i32(d, trailer + 28);
        if uncompressed > 0 && uncompressed as usize != code_len {
            code = inflate(&code, uncompressed as usize)?;
        }
        return Ok(Some(ShaderResource {
            specific_type: names[name_index as usize].clone(),
            platform,
            output_hash,
            instructions,
            code,
            frequency,
        }));
    }
    Ok(None)
}

fn inflate(data: &[u8], size: usize) -> R<Vec<u8>> {
    let mut out = Vec::with_capacity(size);
    flate2::read::ZlibDecoder::new(data).take(size as u64).read_to_end(&mut out).map_err(|e| e.to_string())?;
    if out.len() != size {
        return Err(format!("shader code inflated to {} of {size} bytes", out.len()));
    }
    Ok(out)
}
