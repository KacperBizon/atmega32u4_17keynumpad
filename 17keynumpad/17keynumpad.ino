/*
  17 switch keyboard

          B5(9)   B6(14)  B2(16)   B3(10)
  __________________________________________
  B4(8) |backspace  /       *        -
  E6(7) |   7       8       9       N/A
  D7(6) |   4       5       6        +
  C6(5) |   1       2       3       N/A
  D4(4) |  N/A      0       .      Enter

  LCD I2C 16x2
  ____________
  GND  GND
  VCC  VCC
  2    SDA
  3    SCL

  enter - first press - shows result
        - second press - repeat the operation...
        - changes value of "left" to result of the operation

  del / num - press - deletes last pressed character
            - press after the operation changes value of "left" to result of the operation and deletes last character
            - hold - changes mode, saves left, middle, right
            - hold after the operation changes value of "left" to result of the operation and changes mode

  DISPLAY
  fp64lib 64 bit float  - IEE754 double with few compromises
  display up max        - 12 + 1 + 1 + 2 (numbers + positive/negative + operation + dots)
  display down          - 12 + 1 + 1 (result (truncated to 12 chars) + positive/negative + dot)
*/

#include <Keyboard.h>

#include <LiquidCrystal_I2C.h>
#include <Wire.h>
LiquidCrystal_I2C lcd = LiquidCrystal_I2C(0x27, 16, 2);

#include <fp64lib.h>
#include <stdint.h>
#include <string.h>

const byte rows[] = {8, 7, 6, 5, 4};
const int rowcount = sizeof(rows) / sizeof(rows[0]);

const byte cols[] = {9, 14, 16, 10};
const int colcount = sizeof(cols) / sizeof(cols[0]);

const uint8_t keymap[rowcount][colcount] = {{8, '/', '*', '-'},
                                            {'7', '8', '9', 0},
                                            {'4', '5', '6', '+'},
                                            {'1', '2', '3', 0},
                                            {0, '0', '.', 10}};

bool state[rowcount][colcount] = {};
unsigned long debounce[rowcount][colcount] = {0};
const byte debouncedelay = 6;

bool hybrid = 1;

#define NUM_LEN 16
#define MAX_DIGITS 12
#define SIG_DIGITS 12
#define SCI_FRACTION 8
#define POW_TABLE_MAX 22
#define SNAP_EXPONENT 50
#define LCD_COLS 16
#define MODE_MESSAGE_MS 500

#define F64_ONE 0x3FF0000000000000ULL
#define F64_TEN 0x4024000000000000ULL
#define F64_ABS_MASK 0x7FFFFFFFFFFFFFFFULL
#define F64_SIGN_MASK 0x8000000000000000ULL
#define F64_EXP_MASK 0x7FF0000000000000ULL
#define F64_FRAC_MASK 0x000FFFFFFFFFFFFFULL

#define DIGITS_HIGH 1000000000000ULL
#define DIGITS_LOW 100000000000ULL
#define SCI_HIGH 1000000000ULL

typedef struct {
  char text[NUM_LEN + 1];
  float64_t val;
  bool exact;
} number_t;

static number_t left, right, right2;
static char middle, middle2;
static bool afterenter;
static float64_t pow10_table[POW_TABLE_MAX + 1];

static bool f64_is_zero(float64_t v) { return (v & F64_ABS_MASK) == 0; }
static bool f64_is_finite(float64_t v) { return (v & F64_EXP_MASK) != F64_EXP_MASK; }
static bool f64_is_negative(float64_t v) { return (v & F64_SIGN_MASK) != 0; }

static void pow10_init(void) {
  pow10_table[0] = F64_ONE;
  for (uint8_t i = 1; i <= POW_TABLE_MAX; i++)
    pow10_table[i] = fp64_mul(pow10_table[i - 1], F64_TEN);
}

static float64_t scale_pow10(float64_t v, int16_t p) {
  while (p >= POW_TABLE_MAX) {
    v = fp64_mul(v, pow10_table[POW_TABLE_MAX]);
    p -= POW_TABLE_MAX;
  }
  while (p <= -POW_TABLE_MAX) {
    v = fp64_div(v, pow10_table[POW_TABLE_MAX]);
    p += POW_TABLE_MAX;
  }
  if (p > 0)
    v = fp64_mul(v, pow10_table[p]);
  else if (p < 0)
    v = fp64_div(v, pow10_table[-p]);
  return v;
}

static uint64_t round_u64(float64_t v) {
  uint16_t biased = (uint16_t)((v >> 52) & 0x7FF);
  if (biased < 1022) return 0;
  int16_t e = (int16_t)biased - 1023;
  uint64_t m = (v & F64_FRAC_MASK) | (1ULL << 52);
  if (e >= 63) return UINT64_MAX;
  if (e >= 52) return m << (e - 52);
  uint8_t shift = (uint8_t)(52 - e);
  return (m + (1ULL << (shift - 1))) >> shift;
}

static uint8_t u64_to_str(uint64_t n, char *out) {
  char tmp[21];
  uint8_t len = 0;
  do {
    tmp[len++] = (char)('0' + (uint8_t)(n % 10));
    n /= 10;
  } while (n);
  for (uint8_t i = 0; i < len; i++) out[i] = tmp[len - 1 - i];
  out[len] = 0;
  return len;
}

static int16_t split_decimal(float64_t av, uint64_t *digits) {
  uint16_t biased = (uint16_t)((av >> 52) & 0x7FF);
  int16_t e2 = (int16_t)biased - 1023;
  int16_t e10 = (int16_t)(((int32_t)e2 * 1233L) >> 12);
  uint64_t n = 0;
  for (uint8_t i = 0; i < 6; i++) {
    n = round_u64(scale_pow10(av, (int16_t)(SIG_DIGITS - 1 - e10)));
    if (n >= DIGITS_HIGH)
      e10++;
    else if (n < DIGITS_LOW)
      e10--;
    else
      break;
  }
  *digits = n;
  return e10;
}

static void write_fixed(uint64_t n, int16_t decimals, char *p) {
  char ds[28];
  uint8_t len = u64_to_str(n, ds);
  while (len <= (uint8_t)decimals) {
    memmove(ds + 1, ds, (size_t)len + 1);
    ds[0] = '0';
    len++;
  }
  uint8_t int_len = (uint8_t)(len - decimals);
  memcpy(p, ds, int_len);
  p += int_len;
  uint8_t frac_len = (uint8_t)decimals;
  while (frac_len > 0 && ds[int_len + frac_len - 1] == '0') frac_len--;
  if (frac_len) {
    *p++ = '.';
    memcpy(p, ds + int_len, frac_len);
    p += frac_len;
  }
  *p = 0;
}

static void write_scientific(float64_t av, int16_t e10, char *p) {
  uint64_t n = round_u64(scale_pow10(av, (int16_t)(SCI_FRACTION - e10)));
  if (n >= SCI_HIGH) {
    n = SCI_HIGH / 10;
    e10++;
  }
  if (n < SCI_HIGH / 10) n = SCI_HIGH / 10;
  char ds[28];
  u64_to_str(n, ds);
  *p++ = ds[0];
  uint8_t frac_len = SCI_FRACTION;
  while (frac_len > 0 && ds[frac_len] == '0') frac_len--;
  if (frac_len) {
    *p++ = '.';
    memcpy(p, ds + 1, frac_len);
    p += frac_len;
  }
  *p++ = 'e';
  uint16_t magnitude;
  if (e10 < 0) {
    *p++ = '-';
    magnitude = (uint16_t)(-e10);
  } else {
    magnitude = (uint16_t)e10;
  }
  u64_to_str(magnitude, p);
}

static void format_value(float64_t v, char *out) {
  if (f64_is_zero(v)) {
    strcpy(out, "0");
    return;
  }
  char *p = out;
  if (f64_is_negative(v)) *p++ = '-';
  float64_t av = v & F64_ABS_MASK;
  uint64_t digits;
  int16_t e10 = split_decimal(av, &digits);
  if (e10 >= -10 && e10 <= 11) {
    if (e10 >= -1) {
      write_fixed(digits, (int16_t)(SIG_DIGITS - 1 - e10), p);
    } else {
      write_fixed(round_u64(scale_pow10(av, SIG_DIGITS)), SIG_DIGITS, p);
    }
  } else {
    write_scientific(av, e10, p);
  }
}

static float64_t snap_cancellation(float64_t r, float64_t x, float64_t y) {
  uint64_t ax = x & F64_ABS_MASK;
  uint64_t ay = y & F64_ABS_MASK;
  uint64_t big = ax > ay ? ax : ay;
  if ((big >> 52) <= SNAP_EXPONENT) return r;
  uint64_t limit = big - ((uint64_t)SNAP_EXPONENT << 52);
  return (r & F64_ABS_MASK) < limit ? 0 : r;
}

static void num_clear(number_t *n) {
  n->text[0] = 0;
  n->val = 0;
  n->exact = false;
}

static bool num_empty(const number_t *n) { return n->text[0] == 0; }

static bool num_has_exponent(const number_t *n) { return strchr(n->text, 'e') != NULL; }

static void num_set_text(number_t *n, const char *s) {
  strcpy(n->text, s);
  n->val = 0;
  n->exact = false;
}

static void num_set_value(number_t *n, float64_t v) {
  n->val = f64_is_zero(v) ? 0 : v;
  n->exact = true;
  format_value(v, n->text);
}

static float64_t num_value(number_t *n) {
  if (n->exact) return n->val;
  if (num_empty(n)) return 0;
  return fp64_atof(n->text);
}

static uint8_t num_digit_count(const number_t *n) {
  uint8_t count = 0;
  for (const char *s = n->text; *s; s++)
    if (*s >= '0' && *s <= '9') count++;
  return count;
}

static void num_add_digit(number_t *n, char c) {
  if (num_has_exponent(n)) return;
  if (num_digit_count(n) >= MAX_DIGITS) return;
  size_t len = strlen(n->text);
  if (len == 1 && n->text[0] == '0') {
    n->text[0] = c;
  } else {
    n->text[len] = c;
    n->text[len + 1] = 0;
  }
  n->exact = false;
}

static void num_add_dot(number_t *n) {
  if (num_has_exponent(n)) return;
  if (strchr(n->text, '.')) return;
  if (num_empty(n)) {
    strcpy(n->text, "0.");
  } else {
    size_t len = strlen(n->text);
    n->text[len] = '.';
    n->text[len + 1] = 0;
  }
  n->exact = false;
}

static void num_backspace(number_t *n) {
  size_t len = strlen(n->text);
  if (len == 0) return;
  if (num_has_exponent(n))
    n->text[0] = 0;
  else
    n->text[len - 1] = 0;
  if (strcmp(n->text, "-") == 0) n->text[0] = 0;
  n->exact = false;
}

static void num_trim_dot(number_t *n) {
  size_t len = strlen(n->text);
  if (len && n->text[len - 1] == '.') n->text[len - 1] = 0;
}

static number_t *current(void) {
  if (middle == 0) return &left;
  if (middle2 == 0) return &right;
  return &right2;
}

static void reset_all(void) {
  num_clear(&left);
  num_clear(&right);
  num_clear(&right2);
  middle = 0;
  middle2 = 0;
  afterenter = false;
}

static void show_error(const char *line0, const char *line1) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line0);
  lcd.setCursor(0, 1);
  lcd.print(line1);
  reset_all();
}

static void print_top(void) {
  char line[3 * (NUM_LEN + 1) + 3];
  size_t len;
  line[0] = 0;
  strcat(line, left.text);
  if (middle) {
    len = strlen(line);
    line[len] = middle;
    line[len + 1] = 0;
  }
  strcat(line, right.text);
  if (middle2) {
    len = strlen(line);
    line[len] = middle2;
    line[len + 1] = 0;
  }
  strcat(line, right2.text);
  len = strlen(line);
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(len > LCD_COLS ? line + len - LCD_COLS : line);
}

static void print_bottom(void) {
  lcd.setCursor(0, 1);
  lcd.print(left.text);
}

static bool apply(char op, number_t *a, number_t *b) {
  if (op == 0) return true;
  float64_t x = num_value(a);
  float64_t y = num_value(b);
  float64_t r;
  switch (op) {
    case '/':
      if (f64_is_zero(y)) {
        show_error("nie ma tak", "dobrze");
        return false;
      }
      r = fp64_div(x, y);
      break;
    case '*':
      r = fp64_mul(x, y);
      break;
    case '-':
      r = snap_cancellation(fp64_sub(x, y), x, y);
      break;
    case '+':
      r = snap_cancellation(fp64_add(x, y), x, y);
      break;
    default:
      return true;
  }
  if (!f64_is_finite(r)) {
    show_error("overflow", "");
    return false;
  }
  num_set_value(a, r);
  return true;
}

static bool calculate(void) { return apply(middle, &left, &right); }

static bool calculate2(void) { return apply(middle2, &right, &right2); }

static void delete_last(void) {
  if (middle == 0)
    num_backspace(&left);
  else if (num_empty(&right))
    middle = 0;
  else if (middle2 == 0)
    num_backspace(&right);
  else if (num_empty(&right2))
    middle2 = 0;
  else
    num_backspace(&right2);
}

static bool high_precedence(char key) {
  num_trim_dot(current());
  if (middle == 0) {
    middle = key;
    if (num_empty(&left)) num_set_text(&left, "0");
  } else if (num_empty(&right)) {
    middle = key;
  } else if (middle2 == 0) {
    if (middle == '*' || middle == '/') {
      if (!calculate()) return false;
      middle = key;
      num_clear(&right);
    } else {
      middle2 = key;
    }
  } else if (num_empty(&right2)) {
    middle2 = key;
  } else {
    if (!calculate2()) return false;
    middle2 = key;
    num_clear(&right2);
  }
  return true;
}

static bool low_precedence(char key) {
  num_trim_dot(current());
  if (middle == 0) {
    middle = key;
    if (num_empty(&left)) num_set_text(&left, "0");
  } else if (num_empty(&right)) {
    middle = key;
  } else if (middle2 == 0) {
    if (!calculate()) return false;
    middle = key;
    num_clear(&right);
  } else if (num_empty(&right2)) {
    middle2 = 0;
    if (!calculate()) return false;
    middle = key;
    num_clear(&right);
  } else {
    if (!calculate2()) return false;
    if (!calculate()) return false;
    middle = key;
    num_clear(&right);
    num_clear(&right2);
    middle2 = 0;
  }
  return true;
}

static bool is_digit(char key) { return key >= '0' && key <= '9'; }

static bool is_operator(char key) { return key == '*' || key == '/' || key == '+' || key == '-'; }

static void key_before_result(char key) {
  bool ok = true;
  if (key == '.') {
    num_add_dot(current());
  } else if (is_digit(key)) {
    num_add_digit(current(), key);
  } else if (key == '*' || key == '/') {
    ok = high_precedence(key);
  } else if (key == '+' || key == '-') {
    ok = low_precedence(key);
  } else if (key == 10) {
    print_top();
    if (!calculate2()) return;
    if (!calculate()) return;
    afterenter = true;
    print_bottom();
    return;
  } else if (key == 8) {
    delete_last();
  }
  if (ok) print_top();
}

static void key_after_result(char key) {
  if (is_digit(key) || key == '.') {
    char text[3] = {key, 0, 0};
    if (key == '.') strcpy(text, "0.");
    num_set_text(&left, text);
    middle = 0;
    num_clear(&right);
    middle2 = 0;
    num_clear(&right2);
    afterenter = false;
    print_top();
  } else if (is_operator(key)) {
    middle = key;
    num_clear(&right);
    middle2 = 0;
    num_clear(&right2);
    afterenter = false;
    print_top();
  } else if (key == 10) {
    print_top();
    if (middle2 == 0) {
      if (!calculate()) return;
    } else {
      middle = middle2;
      right = right2;
      middle2 = 0;
      num_clear(&right2);
      print_top();
      if (!calculate()) return;
    }
    print_bottom();
  } else if (key == 8) {
    num_clear(&right);
    middle = 0;
    num_clear(&right2);
    middle2 = 0;
    delete_last();
    afterenter = false;
    print_top();
  }
}

void calcInit(void) {
  pow10_init();
  reset_all();
}

void calcKey(char key) {
  if (afterenter)
    key_after_result(key);
  else
    key_before_result(key);
}

void calcToNumpad(void) {
  if (afterenter) {
    middle = 0;
    num_clear(&right);
    middle2 = 0;
    num_clear(&right2);
  }
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("numpad");
  delay(MODE_MESSAGE_MS);
  lcd.clear();
}

void calcToCalculator(void) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("calculator");
  delay(MODE_MESSAGE_MS);
  print_top();
}


void setup() {
  delay(100);

  for (int k = 0; k < rowcount; k++)
    for (int m = 0; m < colcount; m++)
      state[k][m] = 1;

  for (int i = 0; i < rowcount; i++)
    pinMode(rows[i], INPUT);

  for (int j = 0; j < colcount; j++)
    pinMode(cols[j], INPUT_PULLUP);

  Wire.begin();
  lcd.begin(16, 2);
  lcd.noBlink();
  lcd.noCursor();
  lcd.backlight();
  lcd.setCursor(0, 0);

  calcInit();
  Keyboard.begin();
}

bool heldLong(byte col) {
  for (int t = 0; t < 100; t++) {
    if (digitalRead(col) != 0) return false;
    delay(30);
  }
  return true;
}

void processNumpadKey(char key, byte col) {
  Keyboard.press(key);
  if (key == 8 && heldLong(col)) {
    hybrid = 1;
    calcToCalculator();
  }
}

void processCalculatorKey(char key, byte col) {
  if (key == 8 && heldLong(col)) {
    hybrid = 0;
    calcToNumpad();
    return;
  }
  calcKey(key);
}

void loop() {
  for (int i = 0; i < rowcount; i++) {
    byte row = rows[i];
    pinMode(row, OUTPUT);
    digitalWrite(row, LOW);

    for (int j = 0; j < colcount; j++) {
      byte col = cols[j];
      pinMode(col, INPUT_PULLUP);
      delay(1);

      if (digitalRead(col) == 0) {
        if (state[i][j] == 1) {
          char key = keymap[i][j];
          state[i][j] = 0;
          debounce[i][j] = millis();

          if (key) {
            if (hybrid == 0) {
              processNumpadKey(key, col);
            } else {
              processCalculatorKey(key, col);
            }
          }
        }
      }

      if (state[i][j] == 0) {
        if (digitalRead(col) == 1) {
          if (millis() - debounce[i][j] > debouncedelay) {
            state[i][j] = 1;
            if (keymap[i][j]) Keyboard.release(keymap[i][j]);
          }
        }
      }
      pinMode(col, INPUT);
    }
    pinMode(row, INPUT);
  }
}
