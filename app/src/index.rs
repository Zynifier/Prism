//! Compact, cache-friendly index of every file in the mounted containers.
//!
//! All paths live in one contiguous string buffer; entries and directories
//! reference it by offset. This keeps a million-file game in a few dozen MB and
//! makes search a single linear scan over a lowercase copy of the buffer.

use std::collections::HashMap;

#[derive(Clone, Copy, Debug)]
pub struct FileEntry {
    start: u32,
    len: u32,
    /// Offset of the file name within the path.
    name_off: u16,
    pub dir: u32,
    pub size: u64,
}

#[derive(Debug)]
pub struct Dir {
    pub name: String,
    pub path: String,
    pub parent: Option<u32>,
    pub dirs: Vec<u32>,
    pub files: Vec<u32>,
    /// Total files in this directory and all children.
    pub total_files: u32,
}

pub struct FileIndex {
    buf: String,
    lower: String,
    /// File ids ordered by lowercase path, for exact lookups.
    by_path: Vec<u32>,
    pub files: Vec<FileEntry>,
    pub dirs: Vec<Dir>,
    pub total_size: u64,
}

pub const ROOT: u32 = 0;

impl FileIndex {
    /// Builds the index from the bridge's "path\tsize\n" listing.
    pub fn build(listing: String) -> Self {
        let line_count = listing.as_bytes().iter().filter(|&&b| b == b'\n').count();
        let mut buf = String::with_capacity(listing.len());
        let mut files = Vec::with_capacity(line_count);
        let mut dirs = vec![Dir { name: String::new(), path: String::new(), parent: None, dirs: vec![], files: vec![], total_files: 0 }];
        let mut dir_lookup: HashMap<String, u32> = HashMap::with_capacity(line_count / 16 + 16);
        let mut total_size = 0u64;

        for line in listing.lines() {
            let (path, size) = match line.rsplit_once('\t') {
                Some((p, s)) => (p, s.parse::<u64>().unwrap_or(0)),
                None => (line, 0),
            };
            if path.is_empty() {
                continue;
            }
            let start = buf.len() as u32;
            buf.push_str(path);
            let (dir_path, name_off) = match path.rfind('/') {
                Some(i) => (&path[..i], (i + 1) as u16),
                None => ("", 0),
            };
            let dir = Self::ensure_dir(&mut dirs, &mut dir_lookup, dir_path);
            let id = files.len() as u32;
            dirs[dir as usize].files.push(id);
            files.push(FileEntry { start, len: path.len() as u32, name_off, dir, size });
            total_size += size;
        }

        let lower = buf.to_ascii_lowercase();
        let mut by_path: Vec<u32> = (0..files.len() as u32).collect();
        by_path.sort_unstable_by(|&a, &b| {
            let (ea, eb) = (&files[a as usize], &files[b as usize]);
            lower[ea.start as usize..(ea.start + ea.len) as usize].cmp(&lower[eb.start as usize..(eb.start + eb.len) as usize])
        });
        let mut index = Self { buf, lower, by_path, files, dirs, total_size };
        index.sort_and_count();
        index
    }

    fn ensure_dir(dirs: &mut Vec<Dir>, lookup: &mut HashMap<String, u32>, path: &str) -> u32 {
        if path.is_empty() {
            return ROOT;
        }
        if let Some(&id) = lookup.get(path) {
            return id;
        }
        let (parent_path, name) = match path.rfind('/') {
            Some(i) => (&path[..i], &path[i + 1..]),
            None => ("", path),
        };
        let parent = Self::ensure_dir(dirs, lookup, parent_path);
        let id = dirs.len() as u32;
        dirs.push(Dir { name: name.to_string(), path: path.to_string(), parent: Some(parent), dirs: vec![], files: vec![], total_files: 0 });
        dirs[parent as usize].dirs.push(id);
        lookup.insert(path.to_string(), id);
        id
    }

    fn sort_and_count(&mut self) {
        // Sort children (folders and files) case-insensitively.
        for i in 0..self.dirs.len() {
            let mut sub = std::mem::take(&mut self.dirs[i].dirs);
            sub.sort_by_cached_key(|&d| self.dirs[d as usize].name.to_ascii_lowercase());
            self.dirs[i].dirs = sub;
            let mut fs = std::mem::take(&mut self.dirs[i].files);
            fs.sort_by(|&a, &b| self.lower_name(a).cmp(self.lower_name(b)));
            self.dirs[i].files = fs;
        }
        // Children always have a larger id than their parent, so a reverse pass accumulates totals.
        for i in (0..self.dirs.len()).rev() {
            let total = self.dirs[i].files.len() as u32 + self.dirs[i].total_files;
            self.dirs[i].total_files = total;
            if let Some(p) = self.dirs[i].parent {
                self.dirs[p as usize].total_files += total;
            }
        }
    }

    pub fn path(&self, id: u32) -> &str {
        let e = &self.files[id as usize];
        &self.buf[e.start as usize..(e.start + e.len) as usize]
    }

    pub fn name(&self, id: u32) -> &str {
        let e = &self.files[id as usize];
        &self.buf[(e.start + e.name_off as u32) as usize..(e.start + e.len) as usize]
    }

    fn lower_name(&self, id: u32) -> &str {
        let e = &self.files[id as usize];
        &self.lower[(e.start + e.name_off as u32) as usize..(e.start + e.len) as usize]
    }

    pub fn extension(&self, id: u32) -> &str {
        let name = self.name(id);
        name.rfind('.').map(|i| &name[i + 1..]).unwrap_or("")
    }

    fn lower_path(&self, id: u32) -> &str {
        let e = &self.files[id as usize];
        &self.lower[e.start as usize..(e.start + e.len) as usize]
    }

    /// A file by its full path, ignoring case.
    pub fn find_file(&self, path: &str) -> Option<u32> {
        let wanted = path.to_ascii_lowercase();
        self.by_path.binary_search_by(|&id| self.lower_path(id).cmp(&wanted)).ok().map(|i| self.by_path[i])
    }

    /// Files whose path starts with `prefix`, ignoring case, in path order.
    pub fn files_with_prefix(&self, prefix: &str) -> impl Iterator<Item = u32> + '_ {
        let wanted = prefix.to_ascii_lowercase();
        let start = self.by_path.partition_point(|&id| self.lower_path(id) < wanted.as_str());
        self.by_path[start..].iter().copied().take_while(move |&id| self.lower_path(id).starts_with(wanted.as_str()))
    }

    /// Finds a directory by its full path.
    #[allow(dead_code)]
    pub fn find_dir(&self, path: &str) -> Option<u32> {
        let mut cur = ROOT;
        if path.is_empty() {
            return Some(ROOT);
        }
        for part in path.split('/') {
            cur = *self.dirs[cur as usize].dirs.iter().find(|&&d| self.dirs[d as usize].name == part)?;
        }
        Some(cur)
    }

    /// Case-insensitive search over full paths. Every space-separated term must match.
    /// Returns at most `limit` file ids.
    pub fn search(&self, query: &str, limit: usize) -> (Vec<u32>, bool) {
        let terms: Vec<String> = query.split_whitespace().map(|t| t.to_ascii_lowercase()).collect();
        if terms.is_empty() {
            return (Vec::new(), false);
        }
        let mut out = Vec::new();
        for (i, e) in self.files.iter().enumerate() {
            let hay = &self.lower[e.start as usize..(e.start + e.len) as usize];
            if terms.iter().all(|t| hay.contains(t.as_str())) {
                if out.len() >= limit {
                    return (out, true);
                }
                out.push(i as u32);
            }
        }
        (out, false)
    }

    /// Chain of directory ids from root (exclusive) to `dir` (inclusive).
    pub fn breadcrumb(&self, dir: u32) -> Vec<u32> {
        let mut chain = Vec::new();
        let mut cur = Some(dir);
        while let Some(d) = cur {
            if d == ROOT {
                break;
            }
            chain.push(d);
            cur = self.dirs[d as usize].parent;
        }
        chain.reverse();
        chain
    }
}

pub fn human_size(bytes: u64) -> String {
    const UNITS: [&str; 5] = ["B", "KB", "MB", "GB", "TB"];
    let mut v = bytes as f64;
    let mut u = 0;
    while v >= 1024.0 && u < UNITS.len() - 1 {
        v /= 1024.0;
        u += 1;
    }
    if u == 0 { format!("{bytes} B") } else { format!("{v:.1} {}", UNITS[u]) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn builds_tree() {
        let idx = FileIndex::build("G/Content/b.uasset\t10\nG/Content/A.uasset\t5\nG/Content/Sub/c.umap\t1\nroot.ini\t2\n".into());
        let g = idx.find_dir("G/Content").unwrap();
        let names: Vec<&str> = idx.dirs[g as usize].files.iter().map(|&f| idx.name(f)).collect();
        assert_eq!(names, ["A.uasset", "b.uasset"]);
        assert_eq!(idx.dirs[ROOT as usize].total_files, 4);
        assert_eq!(idx.dirs[g as usize].total_files, 3);
        assert_eq!(idx.search("sub UMAP", 10).0.len(), 1);
        assert_eq!(idx.total_size, 18);
        assert_eq!(idx.find_file("g/content/A.UASSET").map(|f| idx.name(f)), Some("A.uasset"));
        assert_eq!(idx.files_with_prefix("G/CONTENT/").count(), 3);
    }
}
