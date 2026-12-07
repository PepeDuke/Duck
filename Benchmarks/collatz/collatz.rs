// collatz: finds the start below n with the longest Collatz sequence
// (n -> n/2 if even, 3n+1 if odd, until 1). Pure 64-bit integer arithmetic
// with unpredictable branches and no memory traffic.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 100000;
    }
    if preset == "large" {
        return 3000000;
    }
    300000
}

fn chain_length(start: i64) -> i32 {
    let mut value = start;
    let mut length = 1;
    while value != 1 {
        if value % 2 == 0 {
            value = value / 2;
        } else {
            value = 3 * value + 1;
        }
        length += 1;
    }
    length
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);

    let mut best_start = 1;
    let mut best_length = 1;
    for start in 1..n {
        let length = chain_length(start as i64);
        if length > best_length {
            best_length = length;
            best_start = start;
        }
    }
    println!("{}", best_start);
    println!("{}", best_length);
}
