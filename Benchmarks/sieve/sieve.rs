// sieve: Sieve of Eratosthenes, counting the primes up to n. A classic of
// cross-language comparisons; one large bool array with strided writes.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 1000000;
    }
    if preset == "large" {
        return 100000000;
    }
    10000000
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);

    // composite[i] is true once i is known not to be prime.
    let mut composite: Vec<bool> = Vec::new();
    for _i in 0..=n {
        composite.push(false);
    }

    let mut count = 0;
    for i in 2..=n {
        if !composite[i as usize] {
            count += 1;
            let mut j = i as i64 * i as i64;
            while j <= n as i64 {
                composite[j as usize] = true;
                j += i as i64;
            }
        }
    }
    println!("{}", count);
}
