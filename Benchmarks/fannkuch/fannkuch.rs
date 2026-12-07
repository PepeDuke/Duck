// fannkuch-redux (The Computer Language Benchmarks Game): for every
// permutation of 1..n, count the prefix reversals ("pancake flips") needed to
// bring 1 to the front. Prints a checksum and the maximum flip count.
// Small integer arrays, data-dependent branches and loops.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 8;
    }
    if preset == "large" {
        return 11;
    }
    10
}

fn fannkuch(n: i32) {
    let mut perm: Vec<i32> = Vec::new();
    let mut perm1: Vec<i32> = Vec::new();
    let mut count: Vec<i32> = Vec::new();
    for i in 0..n {
        perm.push(0);
        perm1.push(i);
        count.push(0);
    }

    let mut max_flips = 0;
    let mut checksum = 0;
    let mut perm_count = 0;
    let mut r = n;
    loop {
        while r != 1 {
            count[(r - 1) as usize] = r;
            r -= 1;
        }

        for i in 0..n as usize {
            perm[i] = perm1[i];
        }

        let mut flips = 0;
        let mut k = perm[0];
        while k != 0 {
            let mut i = 0usize;
            let mut j = k as usize;
            while i < j {
                let t = perm[i];
                perm[i] = perm[j];
                perm[j] = t;
                i += 1;
                j -= 1;
            }
            flips += 1;
            k = perm[0];
        }

        if flips > max_flips {
            max_flips = flips;
        }
        if perm_count % 2 == 0 {
            checksum += flips;
        } else {
            checksum -= flips;
        }

        // Advance to the next permutation in the counting order.
        loop {
            if r == n {
                println!("{}", checksum);
                println!("{}", max_flips);
                return;
            }
            let perm0 = perm1[0];
            for i in 0..r as usize {
                perm1[i] = perm1[i + 1];
            }
            perm1[r as usize] = perm0;
            count[r as usize] -= 1;
            if count[r as usize] > 0 {
                break;
            }
            r += 1;
        }
        perm_count += 1;
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    fannkuch(size_for(&preset));
}
