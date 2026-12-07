// mandelbrot (The Computer Language Benchmarks Game, checksum variant): walks
// an n-by-n grid over [-1.5, 0.5] x [-1, 1] and counts the points that stay
// bounded for 50 iterations, instead of writing a bitmap. Scalar
// floating-point with an early-exit loop per pixel.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 200;
    }
    if preset == "large" {
        return 4000;
    }
    800
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);
    let max_iterations = 50;

    let mut inside = 0;
    for y in 0..n {
        let ci = 2.0 * y as f64 / n as f64 - 1.0;
        for x in 0..n {
            let cr = 2.0 * x as f64 / n as f64 - 1.5;
            let mut zr = 0.0;
            let mut zi = 0.0;
            let mut tr = 0.0;
            let mut ti = 0.0;
            let mut i = 0;
            while i < max_iterations && tr + ti <= 4.0 {
                zi = 2.0 * zr * zi + ci;
                zr = tr - ti + cr;
                tr = zr * zr;
                ti = zi * zi;
                i += 1;
            }
            if tr + ti <= 4.0 {
                inside += 1;
            }
        }
    }
    println!("{}", inside);
}
