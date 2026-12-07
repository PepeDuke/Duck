// matmul (attractivechaos/plb2): multiplies two generated n-by-n matrices
// with the cache-friendly i-k-j loop order, stored row-major in flat arrays.
// Prints the centre element of the product.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 100;
    }
    if preset == "large" {
        return 1000;
    }
    300
}

fn generate(n: i32) -> Vec<f64> {
    let scale = 1.0 / n as f64 / n as f64;
    let mut m: Vec<f64> = Vec::new();
    for i in 0..n {
        for j in 0..n {
            m.push(scale * (i - j) as f64 * (i + j) as f64);
        }
    }
    m
}

fn multiply(n: i32, a: &Vec<f64>, b: &Vec<f64>) -> Vec<f64> {
    let mut c: Vec<f64> = Vec::new();
    for _i in 0..n * n {
        c.push(0.0);
    }
    for i in 0..n {
        for k in 0..n {
            let aik = a[(i * n + k) as usize];
            for j in 0..n {
                c[(i * n + j) as usize] += aik * b[(k * n + j) as usize];
            }
        }
    }
    c
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);
    let a = generate(n);
    let b = generate(n);
    let c = multiply(n, &a, &b);
    let middle = n / 2;
    println!("{}", format_g(c[(middle * n + middle) as usize]));
}

// Formats a double like C's printf("%g"): six significant digits, trailing
// zeros removed, scientific notation outside 1e-4 <= |x| < 1e6.
fn format_g(x: f64) -> String {
    if x == 0.0 {
        return "0".to_string();
    }
    let scientific = format!("{:.5e}", x);
    let (mantissa, exponent) = scientific.split_once('e').unwrap();
    let exponent: i32 = exponent.parse().unwrap();
    if exponent < -4 || exponent >= 6 {
        let mantissa = trim_zeros(mantissa);
        let sign = if exponent < 0 { '-' } else { '+' };
        format!("{}e{}{:02}", mantissa, sign, exponent.abs())
    } else {
        trim_zeros(&format!("{:.*}", (5 - exponent) as usize, x))
    }
}

fn trim_zeros(text: &str) -> String {
    if text.contains('.') {
        text.trim_end_matches('0').trim_end_matches('.').to_string()
    } else {
        text.to_string()
    }
}
