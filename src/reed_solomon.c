#include "reed_solomon.h"
#include <string.h>

/**
 * Simplified Reed-Solomon error correction implementation
 * Using polynomial arithmetic in GF(2^8)
 */

/* Galois Field multiplication tables */
static uint8_t gf_exp[512];
static uint8_t gf_log[256];
static int g_nsym = 0;

static void init_gf_tables(void)
{
    uint8_t x = 1;
    for (int i = 0; i < 256; i++) {
        gf_exp[i] = x;
        gf_exp[i + 255] = x;
        gf_log[x] = i;
        x = (x << 1) ^ (x & 0x80 ? 0x1d : 0x00);
    }
    gf_log[0] = 0;
}

static uint8_t gf_multiply(uint8_t a, uint8_t b)
{
    if (a == 0 || b == 0) return 0;
    return gf_exp[gf_log[a] + gf_log[b]];
}

static uint8_t gf_inverse(uint8_t a)
{
    return gf_exp[255 - gf_log[a]];
}

/**
 * Compute generator polynomial coefficients for Reed-Solomon
 * g(x) = (x - α^0)(x - α^1)...(x - α^{nsym-1})
 */
static void compute_generator_poly(int nsym, uint8_t *gen_poly)
{
    gen_poly[0] = 1;
    for (int i = 1; i <= nsym; i++) {
        gen_poly[i] = 0;
    }
    
    for (int i = 0; i < nsym; i++) {
        uint8_t root = gf_exp[i];
        for (int j = nsym; j > 0; j--) {
            gen_poly[j] = gf_multiply(gen_poly[j], root) ^ gen_poly[j - 1];
        }
        gen_poly[0] = gf_multiply(gen_poly[0], root);
    }
}

/**
 * Evaluate polynomial at point x in GF(2^8)
 * coeffs[0] is constant term, coeffs[degree] is highest degree
 */
static uint8_t eval_poly(const uint8_t *coeffs, int degree, uint8_t x)
{
    uint8_t result = coeffs[degree];
    for (int i = degree - 1; i >= 0; i--) {
        result = gf_multiply(result, x) ^ coeffs[i];
    }
    return result;
}

/**
 * Compute formal derivative of polynomial
 * For error locator polynomial derivative
 * result must have room for degree coefficients
 */
static void poly_derivative(const uint8_t *poly, int degree, uint8_t *result)
{
    memset(result, 0, degree * sizeof(uint8_t));
    
    for (int i = 1; i <= degree; i++) {
        if (i % 2 == 1) {  /* Only odd powers contribute */
            result[i - 1] = poly[i];
        }
    }
}

/**
 * Calculate syndromes for Reed-Solomon decoding
 * codeword[0] is the highest degree coefficient (transmission order)
 * syndromes[i] = codeword(alpha^i) for i = 0 to nsym-1, matching the
 * generator polynomial roots alpha^0 ... alpha^(nsym-1)
 * Returns number of non-zero syndromes (0 = no errors)
 */
static int calc_syndromes(const uint8_t *codeword, int codeword_len, int nsym, uint8_t *syndromes)
{
    int non_zero_count = 0;
    
    for (int i = 0; i < nsym; i++) {
        uint8_t x = gf_exp[i];
        uint8_t s = 0;
        for (int j = 0; j < codeword_len; j++) {
            s = gf_multiply(s, x) ^ codeword[j];
        }
        syndromes[i] = s;
        if (s != 0) non_zero_count++;
    }
    
    return non_zero_count;
}

/**
 * Berlekamp-Massey algorithm for finding error locator polynomial
 * lambda[] receives Lambda(x) = prod(1 - X_k x), lowest degree first;
 * it must have room for nsym + 1 coefficients
 * Returns degree of error locator polynomial
 */
static int berlekamp_massey(const uint8_t *syndromes, int nsym, uint8_t *lambda)
{
    uint8_t b[256];     /* Copy of lambda before the last length change */
    uint8_t temp[256];
    int l = 0;          /* Current number of assumed errors */
    int m = 1;          /* Steps since the last length change */
    uint8_t last_d = 1; /* Discrepancy at the last length change */
    
    memset(lambda, 0, (nsym + 1) * sizeof(uint8_t));
    memset(b, 0, sizeof(b));
    lambda[0] = 1;
    b[0] = 1;
    
    for (int k = 0; k < nsym; k++) {
        /* Compute discrepancy */
        uint8_t d = syndromes[k];
        for (int i = 1; i <= l; i++) {
            d ^= gf_multiply(lambda[i], syndromes[k - i]);
        }
        
        if (d == 0) {
            m++;
            continue;
        }
        
        /* lambda(x) -= (d / last_d) * x^m * b(x) */
        uint8_t scale = gf_multiply(d, gf_inverse(last_d));
        memcpy(temp, lambda, (nsym + 1) * sizeof(uint8_t));
        for (int i = 0; i + m <= nsym; i++) {
            lambda[i + m] ^= gf_multiply(scale, b[i]);
        }
        
        if (2 * l <= k) {
            l = k + 1 - l;
            memcpy(b, temp, (nsym + 1) * sizeof(uint8_t));
            last_d = d;
            m = 1;
        } else {
            m++;
        }
    }
    
    return l;
}

/**
 * Chien search: find roots of error locator polynomial
 * Positions are byte indexes into the codeword (0 = first byte)
 * Returns number of errors found
 */
static int chien_search(const uint8_t *lambda, int lambda_degree, int codeword_len,
                        int *error_positions, int max_errors)
{
    int num_errors = 0;
    
    for (int pos = 0; pos < codeword_len; pos++) {
        int power = codeword_len - 1 - pos;  /* x^power holds this byte */
        uint8_t x_inv = gf_exp[(255 - power) % 255];
        
        if (eval_poly(lambda, lambda_degree, x_inv) == 0) {
            if (num_errors >= max_errors) return -1;
            error_positions[num_errors++] = pos;
        }
    }
    
    return num_errors;
}

/**
 * Forney algorithm: calculate error magnitudes
 * Returns 0 on success, -1 on failure
 */
static int forney_algorithm(const uint8_t *syndromes, int nsym, const uint8_t *lambda,
                            int lambda_degree, int codeword_len, const int *error_positions,
                            uint8_t *error_magnitudes, int num_errors)
{
    uint8_t omega[255];        /* Error evaluator: S(x) * Lambda(x) mod x^nsym */
    uint8_t lambda_prime[255]; /* Derivative of lambda */
    
    for (int i = 0; i < nsym; i++) {
        omega[i] = 0;
        for (int j = 0; j <= i && j <= lambda_degree; j++) {
            omega[i] ^= gf_multiply(lambda[j], syndromes[i - j]);
        }
    }
    
    poly_derivative(lambda, lambda_degree, lambda_prime);
    
    for (int i = 0; i < num_errors; i++) {
        int power = codeword_len - 1 - error_positions[i];
        uint8_t x = gf_exp[power];                  /* X_k = alpha^power */
        uint8_t x_inv = gf_exp[(255 - power) % 255];
        
        uint8_t omega_val = eval_poly(omega, nsym - 1, x_inv);
        uint8_t lambda_prime_val = eval_poly(lambda_prime, lambda_degree - 1, x_inv);
        
        if (lambda_prime_val == 0) {
            return -1;  /* Cannot compute error magnitude */
        }
        
        /* First consecutive root is alpha^0, so Y_k = X_k * omega / lambda' */
        error_magnitudes[i] = gf_multiply(x, gf_multiply(omega_val, gf_inverse(lambda_prime_val)));
    }
    
    return 0;
}

/**
 * Compute Reed-Solomon parity bytes using generator polynomial
 */
static void rs_calc_parity(uint8_t *data, int data_len, uint8_t *parity, int nsym)
{
    uint8_t *gen_poly = malloc((nsym + 1) * sizeof(uint8_t));
    if (!gen_poly) return;  /* Error, but void */
    
    compute_generator_poly(nsym, gen_poly);
    
    memset(parity, 0, nsym);
    
    for (int i = 0; i < data_len; i++) {
        uint8_t feedback = data[i] ^ parity[nsym - 1];
        
        for (int j = nsym - 1; j > 0; j--) {
            parity[j] = parity[j - 1] ^ gf_multiply(feedback, gen_poly[j]);
        }
        parity[0] = gf_multiply(feedback, gen_poly[0]);
    }
    
    free(gen_poly);
}

int rs_init(int nsym)
{
    if (nsym <= 0 || nsym > 255) return -1;
    
    init_gf_tables();
    g_nsym = nsym;
    return 0;
}

int rs_encode(uint8_t *input, size_t input_len, uint8_t *output, size_t *output_len, int nsym)
{
    if (!input || !output || !output_len || nsym <= 0 || nsym > 255) return -1;
    if (input_len + nsym > 255) return -1;
    
    /* Copy data to output */
    memcpy(output, input, input_len);
    
    /* Calculate parity bytes */
    rs_calc_parity(input, input_len, output + input_len, nsym);
    
    *output_len = input_len + nsym;
    return 0;
}

int rs_decode(uint8_t *input, size_t input_len, uint8_t *output, size_t *output_len, int nsym)
{
    if (!input || !output || !output_len || nsym <= 0 || nsym > 255) return -1;
    if (input_len <= (size_t)nsym || input_len > 255) return -1;
    
    int n = (int)input_len;
    int data_len = n - nsym;
    
    /*
     * rs_encode stores the parity register lowest degree first, so reverse
     * it to get the codeword in transmission order (highest degree first).
     */
    uint8_t codeword[255];
    memcpy(codeword, input, data_len);
    for (int i = 0; i < nsym; i++) {
        codeword[data_len + i] = input[n - 1 - i];
    }
    
    uint8_t syndromes[255];
    int num_errors = 0;
    
    if (calc_syndromes(codeword, n, nsym, syndromes) != 0) {
        uint8_t lambda[256];
        int error_positions[128];
        uint8_t error_magnitudes[128];
        
        int lambda_degree = berlekamp_massey(syndromes, nsym, lambda);
        if (lambda_degree <= 0 || lambda_degree > nsym / 2) {
            return -1;  /* Too many errors to correct */
        }
        
        num_errors = chien_search(lambda, lambda_degree, n, error_positions, lambda_degree);
        if (num_errors != lambda_degree) {
            return -1;  /* Error locations outside the codeword */
        }
        
        if (forney_algorithm(syndromes, nsym, lambda, lambda_degree, n,
                             error_positions, error_magnitudes, num_errors) != 0) {
            return -1;
        }
        
        for (int i = 0; i < num_errors; i++) {
            codeword[error_positions[i]] ^= error_magnitudes[i];
        }
        
        /* Make sure the corrected block is a valid codeword */
        if (calc_syndromes(codeword, n, nsym, syndromes) != 0) {
            return -1;
        }
    }
    
    memcpy(output, codeword, data_len);
    *output_len = data_len;
    
    return num_errors;
}
