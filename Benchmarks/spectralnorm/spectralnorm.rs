// spectral-norm (The Computer Language Benchmarks Game): power method for the
// spectral norm of the infinite matrix A(i, j) = 1 / ((i+j)(i+j+1)/2 + i + 1).
// Tight double loops over flat arrays plus an integer-to-double conversion.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 100;
    }
    if preset == "large" {
        return 3000;
    }
    1000
}

fn a(i: i32, j: i32) -> f64 {
    1.0 / ((i + j) * (i + j + 1) / 2 + i + 1) as f64
}

// out = A * v
fn multiply_av(n: i32, v: &Vec<f64>, out: &mut Vec<f64>) {
    for i in 0..n {
        let mut sum = 0.0;
        for j in 0..n {
            sum += a(i, j) * v[j as usize];
        }
        out[i as usize] = sum;
    }
}

// out = transpose(A) * v
fn multiply_atv(n: i32, v: &Vec<f64>, out: &mut Vec<f64>) {
    for i in 0..n {
        let mut sum = 0.0;
        for j in 0..n {
            sum += a(j, i) * v[j as usize];
        }
        out[i as usize] = sum;
    }
}

// out = transpose(A) * A * v, using scratch for the middle product
fn multiply_atav(n: i32, v: &Vec<f64>, out: &mut Vec<f64>, scratch: &mut Vec<f64>) {
    multiply_av(n, v, scratch);
    multiply_atv(n, scratch, out);
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);

    let mut u: Vec<f64> = Vec::new();
    let mut v: Vec<f64> = Vec::new();
    let mut scratch: Vec<f64> = Vec::new();
    for _i in 0..n {
        u.push(1.0);
        v.push(0.0);
        scratch.push(0.0);
    }

    for _iteration in 0..10 {
        multiply_atav(n, &u, &mut v, &mut scratch);
        multiply_atav(n, &v, &mut u, &mut scratch);
    }

    let mut v_bv = 0.0;
    let mut vv = 0.0;
    for i in 0..n as usize {
        v_bv += u[i] * v[i];
        vv += v[i] * v[i];
    }
    println!("{}", format_g((v_bv / vv).sqrt()));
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
