# Language Guide

Coi is a statically-typed language. This guide covers the core language features.

## Naming Conventions

Coi enforces naming conventions to distinguish between different constructs:

| Construct | Convention | Example | Enforced |
|-----------|------------|---------|----------|
| Components | `UpperCase` | `component Counter` | ✓ Yes |
| Pod types | `UpperCase` | `pod User` | ✓ Yes |
| Enums | `UpperCase` | `enum Mode` | ✓ Yes |
| Modules | `UpperCase` | `module MyLib` | ✓ Yes |
| Generic type parameters | `UpperCase` | `def first<T>(...)` | ✓ Yes |
| Methods and functions | `lowerCase` | `def handleClick()` | ✓ Yes |
| Signals | `lowerCase` | `signal pulse(int sequence);` | ✓ Yes |
| Variables | `lowerCase` | `mut int count` | Recommended |

**Enforced conventions** will cause compile errors:

```tsx
// ✓ Correct
pod User { string name; }
enum Status { Active, Inactive }
def handleClick() : void { }

// ✗ Compile errors
pod user { }       // Error: Pod type name must start with uppercase
enum status { }    // Error: Enum type name must start with uppercase
module myLib;      // Error: Module name must start with uppercase
def HandleClick()  // Error: Method name must start with lowercase
```

**Why this matters:** When you write `Name(...)`, Coi treats it as component/type construction. Writing `name(...)` is a function call. This distinction enables clean JSX-like syntax without ambiguity.

**Names that are keywords elsewhere** are fine. Coi's block keywords (`style`, `view`, `mount`, `tick`, `init`) only mean something at the start of a component member, so a variable, parameter, field or prop can be called `style`. Words that are keywords in the C++ the compiler writes (`or`, `and`, `not`, `class`, `delete`, `new`, `template`...) work too: in the generated code every lower-case name carries a trailing underscore (`count` is `count_`), so nothing you name can clash with C++ or with the runtime, while JSON keys and HTML attributes keep the name as written. Only Coi's own structural keywords (`component`, `def`, `pod`, `pub`, `mut`, `if`...) can't be names.

## Modules and Imports

Coi uses a comprehensive module system to organize code and control visibility.

### Module Declaration

Each file defines which module it belongs to using the `module` keyword at the top of the file. Module names must start with an uppercase letter.

```tsx
// Button.coi
module TurboUI;  // Defines scope "TurboUI"

pub component Button { ... }
```

If no `module` declaration is present, the file belongs to the **default module**.

### Visibility (`pub`)

By default, all components, types, and functions are **module-internal**. They are only visible to other files within the same module. To make them available to other modules, you must use the `pub` keyword.

| Keyword | Visibility | Description |
|---------|------------|-------------|
| (none) | Module-Internal | Visible to any file with the same `module Name;` |
| `pub` | Public | Visible to any file that imports it |

### Importing

Use the `import` statement to make components from other files available.

```tsx
// Local imports (relative to current file)
import "ui/Button.coi";
import "utils/Math.coi";

// Package imports (from .coi/pkgs/)
import "@coi/pdf";            // resolves to .coi/pkgs/coi/pdf/Mod.coi
import "@acme/utils/Button.coi";       // resolves to .coi/pkgs/acme/utils/Button.coi
```

**Key Rules:**
1. **Explicit Imports:** You must import every file you use directly.
2. **Package Imports:** Paths starting with `@` resolve to `.coi/pkgs/`. Just `@<scope>/<package-name>/` imports `Mod.coi` by default.
3. **Accessing Components:**
   - **Same Module:** Access components directly by name (e.g., `<Button />`).
   - **Different Module:** Access via module prefix (e.g., `<TurboUI::Button />`).
4. **Calling Functions:** `pub` top-level functions from another module are called with the same prefix (e.g., `TurboUI::clamp(x, 0, 10)`). See [Top-Level Functions](#top-level-functions).

### Re-exporting with `pub import`

Use `pub import` to re-export components from another file. This is useful for creating package entry points:

```tsx
// Mod.coi - Package entry point
module MyPkg;

pub import "src/ui/Button.coi";
pub import "src/ui/Card.coi";
pub import "src/ui/Input.coi";
```

Now consumers can import just the package to access all components:

```tsx
// App.coi
import "@your-org/my-pkg";  // imports Mod.coi by default

component App {
    view {
        <MyPkg::Button label="Click" />
        <MyPkg::Card title="Hello" />
    }
}
```

Without `pub import`, consumers would need to import each component file directly.

## Types

### Primitive Types

```tsx
// Integers - signed
int8 tiny = 127;           // 8-bit signed (-128 to 127)
int16 small = 32000;       // 16-bit signed
int32 count = 42;          // 32-bit signed (default)
int64 big = 9000000000;    // 64-bit signed
int num = 42;              // Alias for int32

// Integers - unsigned
uint8 byte = 255;          // 8-bit unsigned (0 to 255)
uint16 port = 8080;        // 16-bit unsigned
uint32 id = 4000000000;    // 32-bit unsigned
uint64 huge = 10000000000; // 64-bit unsigned
uint64 seed = 0xcbf29ce484222325; // past int64's range: a uint64 literal, fits nothing else

// Hexadecimal literals (0x prefix)
int GL_ARRAY_BUFFER = 0x8892;      // WebGL constant
uint32 color = 0xFF00FF;           // RGB color value
int mask = 0x4000;                 // Bit mask

// Binary literals (0b prefix)
int flags = 0b1010;                // Binary value (10 in decimal)
int bitMask = 0b11110000;          // Bit mask pattern

// Floating point
float32 precise = 3.14;    // 32-bit float (single precision)
float64 speed = 3.14159;   // 64-bit float (double precision)
float far = 1.0e9;         // exponent notation is always a float
float ratio = 0.5;         // Alias for float64

// Other primitives
string name = "Coi";       // String
bool active = true;        // Boolean
```

### Arrays

```tsx
// Dynamic arrays - size can change at runtime
int[] scores = [10, 20, 30]; 
string[] tags = ["web", "fast"];
mut float[] prices = [];     // Mutable empty array

// Fixed-size arrays - size known at compile time
int[5] fixedNums = [1, 2, 3, 4, 5];
float[3] coords = [0.0, 0.0, 0.0];

// Repeat initializer [value; count]
int[] zeros = [0; 100];      // Array of 100 zeros
int[] tens = [10; 5];        // [10, 10, 10, 10, 10]
```

### Maps

Maps are key-value collections where values are accessed by key rather than index. The syntax is `ValueType[KeyType]`.

```tsx
// Map declarations - ValueType[KeyType]
int[string] ageByName;           // string keys, int values
string[int] nameById;            // int keys, string values
mut float[string] scores;        // Mutable map

// Setting values
mut int[string] ages;
ages["alice"] = 25;
ages["bob"] = 30;

// Getting values
int aliceAge = ages["alice"];    // Returns 25
```

A map declared without a value starts empty; `= {}` says the same (`mut int[string] seen = {};`).

### Dynamic Array Methods (T[])

```tsx
mut int[] nums = [1, 2, 3];

// Size and state
int len = nums.size();       // Get length
bool empty = nums.isEmpty(); // Check if empty

// Modification (requires mut)
nums.push(4);                // Add element to end
nums.pop();                  // Remove last element
nums.clear();                // Remove all elements
nums.remove(0);              // Remove element at index
nums.sort();                 // Sort in ascending order
nums.sortBy(x => 0 - x);     // by a key from each element (see below); sortByDescending too
nums.append([5, 6]);         // Add every element of another array

// Search
int idx = nums.indexOf(2);   // Find index of value (-1 if not found)
bool has = nums.contains(2); // Check if value exists

// Index access
int first = nums[0];
nums[0] = 100;               // Requires mut

// Copies
int[] some = nums.slice(1, 2); // 2 elements from index 1 (fewer past the end)
int[] rest = nums.slice(2);    // from index 2 to the end
```

### Searching with an Inline Function

The search methods take an inline function: a name, `=>`, and one expression that says true or false for an element. It runs inside the call, so it can read anything in scope, and the compiler puts it straight into the loop. Nothing is allocated.

```tsx
mut TextBlock[] blocks = page.blocks;

int i = blocks.indexOf(b => b.id == 7);          // the first one, -1 when none
bool any = blocks.contains(b => b.y > cutoff);   // the same as any()
blocks.remove(b => b.id == 7);                   // every one that says true (requires mut)
TextBlock[] wide = blocks.filter(b => b.w > 400.0);
int n = blocks.count(b => b.font == "mono");
bool allDone = todos.all(t => t.done);
```

Sorting by a field takes one that gives each element its key, a number or a string, instead of true or false. Each key is worked out once, and elements with the same key keep their order, so sorting by one thing after another sorts by both:

```tsx
mut Row[] rows = list;
rows.sortBy(r => r.name.toLower());   // a to z
rows.sortByDescending(r => r.owed);   // largest first; equal amounts stay a to z
```

The element's type comes from the array, so there is nothing to annotate. An inline function goes nowhere else: not into a variable, not to another function, not to a callback. For that, write a method and pass `&name`. Its body is one expression; for more, a method as well.

### Fixed-Size Array Methods (T[N])

```tsx
mut int[5] fixed = [5, 3, 1, 4, 2];

// Size and state
int len = fixed.size();       // Get length (always N)
bool empty = fixed.isEmpty(); // Check if empty

// Modification (requires mut)
fixed.sort();                 // Sort in ascending order
fixed.fill(0);                // Fill all elements with value

// Search
int idx = fixed.indexOf(3);   // Find index of value (-1 if not found)
bool has = fixed.contains(3); // Check if value exists
int big = fixed.count(x => x > 3);   // inline functions work here too (not remove/filter)

// Index access
int first = fixed[0];
fixed[0] = 100;               // Requires mut
```

### Map Methods (V[K])

```tsx
mut int[string] ages;

// Add entries
ages["alice"] = 25;
ages["bob"] = 30;

// Size and state
int count = ages.size();      // Get number of entries
bool empty = ages.empty();    // Check if empty

// Search
bool has = ages.contains("alice");  // Check if key exists

// Removal (requires mut)
ages.erase("bob");            // Remove entry by key
ages.clear();                 // Remove all entries

// Key access
int age = ages["alice"];      // Get value by key
ages["alice"] = 26;           // Set value by key (requires mut)

// Iteration - iterates over keys
for name in ages {
    System.log(name);       // Prints each key
    System.log(ages[name]); // Access value via key
}
```

### Strings

```tsx
string text = "Hello, World!";

// Properties
int len = text.length();      // Get length
bool empty = text.isEmpty();  // Check if empty

// Access
int ch = text.charAt(0);      // Byte at index, 0-255 (strings are UTF-8)
string c = text.at(0);        // "H" - one-character string, "" past the end

// Substrings
string sub = text.subStr(7);      // "World!" - from index to end
string sub2 = text.subStr(0, 5);  // "Hello" - from index with length

// Search
bool has = text.contains("World"); // Check if substring exists
bool hi = text.startsWith("Hello"); // true; "" always matches
bool bang = text.endsWith("!");     // true
int at = text.indexOf("o");         // 4: first occurrence, -1 when there is none
int next = text.indexOf("o", 5);    // 7: the first one at or after an index

// Trimming
string trimmed = text.trim();       // Remove whitespace from both ends
string left = text.trimStart();     // Remove leading whitespace
string right = text.trimEnd();      // Remove trailing whitespace

// Case (ASCII letters only; other bytes, so all of UTF-8 beyond ASCII, stay as they are)
string lower = text.toLower();      // "hello, world!"
string upper = text.toUpper();      // "HELLO, WORLD!"

// Bytes (UTF-8)
uint8[] bytes = text.toBytes();
string back = string.fromBytes(bytes);

// Methods work on any expression
int n = "abc".length();
string s = (count + 1).toString();
```

### String Interpolation

**Both string types support `${expr}` interpolation:**

```tsx
string name = "Alice";
int age = 25;

// Regular strings
string greeting = "Hello, ${name}! You are ${age} years old.";

// Template strings (backticks)
string greeting2 = `Hello, ${name}! You are ${age} years old.`;
```

**Escaping interpolation:**

Use `\$` to include a literal `$` character:

```tsx
string code = "Use \${variable} for interpolation";
// Result: "Use ${variable} for interpolation"
```

**Regular strings (`"..."`)** - Require escape sequences:

```tsx
string text = "Line 1\nLine 2";  // Newline with \n
string quote = "He said \"Hello\"";  // Quotes with \"
string path = "C:\\Users\\name";  // Backslash with \\
string crlf = "a\r\nb";            // Also \t, \r, \0, \' and \$ (a literal dollar before a brace)
// Anything else after a backslash is an error
```

**Template strings (`` `...` ``)** - Multi-line, minimal escaping:

```tsx
string title = "Breaking Bad";
int id = 1;

// Multi-line with interpolation - perfect for JSON!
string jsonData = `
[
    {"title": "${title}", "id": ${id}},
    {"title": "Game of Thrones", "id": 2}
]`;

// Literal braces don't need escaping (only ${} is interpolation)
string json = `{"name": "Alice", "age": 25}`;
string html = `<div class="title">${title}</div>`;

// Only escape backticks themselves
string example = `Use \` for backticks`;
```

**Key differences:**
- Regular strings: Need `\"`, `\n`, `\\` for quotes, newlines, backslashes
- Template strings: Preserve whitespace/newlines, only escape `` \` ``
- Both: Support `${variable}` interpolation and `\$` escaping

`${...}` takes any expression: `${items.size()}`, `${Math.PI * 2.0}`, `${done ? "yes" : "no"}`, even another template. Numbers, strings, bools and enums can go in; an array or a pod is an error. Floats print like JavaScript: `3.0` prints `3`, `0.1 + 0.2` prints `0.30000000000000004`.

## Math Library

Coi provides a built-in `Math` type with mathematical constants and functions. All members are accessed using `Math.name` syntax.

### Constants

```tsx
float pi = Math.PI;          // π ≈ 3.14159
float halfPi = Math.HALF_PI; // π/2 ≈ 1.57079
float tau = Math.TAU;        // 2π ≈ 6.28318
float d2r = Math.DEG2RAD;    // Degrees to radians multiplier
float r2d = Math.RAD2DEG;    // Radians to degrees multiplier
float e = Math.E;            // ≈ 2.71828
```

### Basic Functions

```tsx
float absolute = Math.abs(-5.0);      // 5.0
float squareRoot = Math.sqrt(16.0);   // 4.0
float power = Math.pow(2.0, 10.0);    // 1024.0
float length = Math.hypot(3.0, 4.0);  // 5.0
float grow = Math.exp(1.0);           // e
float ln = Math.log(Math.E);          // 1.0, also log2 and log10
```

### Trigonometric Functions

All trig functions use radians:

```tsx
float sineValue = Math.sin(Math.PI / 2.0);     // 1.0
float cosineValue = Math.cos(0.0);              // 1.0
float tangentValue = Math.tan(Math.PI / 4.0);  // 1.0
float angle = Math.atan2(dy, dx);               // direction of (dx, dy)
float back = Math.asin(1.0);                    // also acos, atan

// Convert degrees to radians
float angleRad = 90.0 * Math.DEG2RAD;
float sine = Math.sin(angleRad);  // 1.0
```

### Random Number Generation

```tsx
// Random float between 0.0 and 1.0
float rand = Math.random();

// Seeded random (for reproducible sequences)
float seeded = Math.random(42);  // Same seed produces same result
```

### Utility Functions

```tsx
// Min/Max
float smaller = Math.min(10.0, 20.0);   // 10.0
float larger = Math.max(10.0, 20.0);    // 20.0

// Clamp value between min and max
float clamped = Math.clamp(15.0, 0.0, 10.0);  // 10.0

// on whole numbers they stay whole (abs too)
int lives = Math.max(hearts - 1, 0);    // an int

// Linear interpolation
float mid = Math.lerp(0.0, 100.0, 0.5);  // 50.0 (t=0.5 is halfway)

// Rounding
float down = Math.floor(3.7);   // 3.0
float up = Math.ceil(3.2);      // 4.0
float nearest = Math.round(3.5); // 4.0, halves round away from zero
float cut = Math.trunc(-3.7);    // -3.0
```

### Example Usage

```tsx
component Circle {
    mut float angle = 0.0;
    mut float x = 0.0;
    mut float y = 0.0;
    
    def update() : void {
        angle = angle + 0.1;
        
        // Calculate circular motion
        x = Math.cos(angle) * 100.0;
        y = Math.sin(angle) * 100.0;
        
        // Keep angle in valid range
        if (angle > Math.TAU) {
            angle = 0.0;
        }
    }
}
```

## Html

Two helpers for apps that build or read HTML strings, on a built-in `Html` type.

```tsx
string safe = Html.escape("a < b & c");        // "a &lt; b &amp; c" (also " and ')
el.setInnerHtml(Html.escape(title));           // the text shows as typed

string text = Html.toText("<p>Hi <b>there</b></p><p>x &amp; y</p>");
// "Hi there\nx & y": tags go, a <br> or the end of a block element (p, div, li,
// h1-h6, tr, blockquote, pre) is a line break, a table cell's end (td, th) a tab
// between cells, the common entities are decoded
```

## Url

```tsx
string q = Url.encode("a+b@x.com & more");   // "a%2Bb%40x.com%20%26%20more", like encodeURIComponent
string back = Url.decode(q);                 // "a+b@x.com & more"
```

## Date

`Date.format` lays an epoch time (milliseconds, as `System.getDateNow()` gives it) out as local time. The calendar math is Coi's own; the platform only supplies the timezone offset at that instant.

```tsx
string when = Date.format(System.getDateNow(), "ddd D MMM [at] H:mm");   // "Tue 7 Oct at 10:15"
int hour = Date.format(ms, "H").toInt();
```

Tokens: `YYYY` `YY`, `MMMM` `MMM` `MM` `M`, `dddd` `ddd` (English names), `DD` `D`, `HH` `H` (24h), `hh` `h` (12h), `mm` `m`, `ss` `s`, `A` `a`. Text in `[brackets]` is kept as it is; everything else is copied through.

## Pod Types

Pod types (Plain Old Data) are simple value types (like structs in other languages) that group related fields together. Unlike platform types (Canvas, Audio, etc.), pod types are **copyable** and can be freely passed around.

### Declaring Pod Types

Pod types can be declared globally or inside components:

```tsx
// Global pod type
pod User {
    string name;
    int age;
    string email;
}

// Inside a component
component App {
    pod Config {
        string host;
        int port;
        bool secure;
    }
    
    mut Config config;
}
```

### Generic Pod Types

Pod types can be generic using one or more type parameters:

```tsx
pod Result<T> {
    bool ok;
    T value;
    string error;
}

pod Pair<A, B> {
    A first;
    B second;
}
```

**Rules:**
- Type parameter names are required to start with an uppercase letter (for example: `T`, `A`, `B`)
- You can use generic types as field types (for example: `Result<int>`, `Pair<string, int>`)
- Arrays are supported with generics (for example: `Result<int[]>`)

### Field Rules

- **No modifiers**: Pod fields cannot use `pub` or `mut` modifiers
- **Value types only**: Pod fields cannot contain no-copy types like `Canvas`, `Audio`, `WebSocket`, etc.
- **Any primitive or pod type**: Can use `int`, `float`, `string`, `bool`, arrays, and other pod types

```tsx
pod Point {
    float x;
    float y;
}

pod Rectangle {
    Point topLeft;     // Nested pod type - OK
    Point bottomRight;
    string label;
}

pod BadData {
    Canvas canvas;     // ERROR: Canvas is a no-copy type
    Audio sound;       // ERROR: Audio is a no-copy type
}
```

### Initialization

A pod starts with every field at zero, `false` or empty: `mut User user;` is a user with an empty name and age 0, as a local, a component's state or a field of another pod, `mut` or not.

A field can say what it starts as instead:

```tsx
pod Face {
    int mode;
    float pupil = 1.0;
    string label = "plain";
    Mood mood = Mood::Happy;
    int[] dots = [1, 2, 3];
    Eyes eyes = Eyes{lashes = true};
}

Face a = Face{mode = 2};   // pupil 1.0, label "plain", the rest as declared
Face b = Face{};           // every field at its default, mode at 0
mut Face c;                // the same
```

A literal that leaves a field out, by name or by stopping early in position (`Face{2}`), gives it its default, and so does `Json.parse` when the JSON has no such key (`meta.has` is still false for it). The default has to fit the field's type.

Use aggregate initialization syntax with curly braces. Both positional and named field syntax are supported:

```tsx
component App {
    mut User user;
    
    init {
        // Positional initialization (fields in declaration order)
        user = User{"Alice", 25, "alice@example.com"};
        
        // Named initialization (any order, more readable)
        user = User{name = "Alice", age = 25, email = "alice@example.com"};
        
        // Named with trailing comma
        user = User{
            name = "Bob",
            age = 30,
            email = "bob@example.com",
        };
        
        // Move with named syntax
        mut string email = "charlie@example.com";
        user = User{name = "Charlie", age = 35, email := email};
    }
}
```

### Copying and Moving

Pod types are value types and support both copying and moving:

```tsx
mut User user1 = User{"Bob", 30, "bob@example.com"};

// Copy (both variables are valid)
mut User user2 = user1;

// Move (user3 becomes invalid after move)
mut User user3 = User{"Charlie", 35, "charlie@example.com"};
mut User user4 := user3;  // user3 is now invalid
```

### Comparing

`==` and `!=` compare values, not identity: two pods are equal when every field is, two arrays
when they hold equal elements in the same order, two maps when they have the same keys with
equal values. Unions compare the same way. An array literal compares with an array directly:

```tsx
bool same = user1 == user2;              // field by field
bool none = tags == [];                  // the literal takes the array's type
bool seen = points.any(p => p == origin);
```

### References

Pod types support references like any other type:

```tsx
def updateUser(mut User& u) : void {
    u.age = u.age + 1;
}

mut User user = User{"Dave", 28, "dave@example.com"};
updateUser(&user);  // Pass by reference
```

### Arrays of Pod Types

You can create arrays of pod types:

```tsx
pod Item {
    string name;
    int quantity;
}

mut Item[] inventory = [
    Item{"Apple", 5},
    Item{"Banana", 3},
    Item{"Orange", 7}
];

// Use in loops
for item in inventory {
    print(item.name);
}
```

### JSON Parsing

Pod types can be automatically parsed from JSON using `Json.parse()` and consumed via `match`:

```tsx
pod User {
    string name;
    int age;
    string email;
}

component App {
    mut User user;

    init {
        string json = `{"name": "Alice", "age": 25}`;
        match (Json.parse(User, json)) {
            Success(User data, Meta meta) => {
                user = data;
                if (meta.has(User.name)) {
                    System.log("Name found: " + data.name);
                }
            };
            Error(string error) => {
                System.log("Parse error: " + error);
            };
        };
    }
}
```

For each pod type, a corresponding **Meta struct** is automatically generated. Check field presence with `meta.has(Type.field)`:

```tsx
if (meta.has(User.name)) { /* ... */ }
if (meta.has(User.email)) { /* ... */ }
```

See [API Reference - JSON](api-reference.md#json) for more details and examples.

### Unions

A value that is one of several shapes is a `union`: one of several pods at a time, told apart by a string field, the tag. Fields declared in the union itself are on every alternative, next to the tag.

```tsx
pod Click { float x; float y; }
pod Key { string code; }
pod Resize { int width; int height; }

// one event from an input log; "kind" says which
union Event(string kind) {
    int64 time;                   // on every event
    "click" => Click;
    "keydown" | "keyup" => Key;   // two tag values, one shape
    "resize" => Resize;
}
```

A union is a value like a pod: copyable, no allocation, one struct holding whichever alternative it is. It is made from an alternative and takes that alternative's first tag; the tag and the shared fields are ordinary fields:

```tsx
mut Event e = Key{code = "Enter"};   // e.kind is "keydown"
e.kind = "keyup";
e.time = System.getDateNow().toInt64();
```

`match` tells the alternatives apart, binding the pod inside:

```tsx
match (e) {
    Click(Click c) => { System.log(`click at ${c.x}, ${c.y} at ${e.time}`); };
    Key(Key k) => { if (e.kind == "keyup") System.log("released " + k.code); };
    else => { System.log("resized"); };
};
```

`Json.parse(Event, text)` reads the tag first and parses the alternative it names; a tag no alternative is for is an `Error`. Inside a pod or an array a union parses the same way, and a tag nobody claims leaves the field as none, which no `match` arm matches. `Json.stringify` writes the tag, the shared fields and the alternative's fields as one flat object, so a union round-trips through JSON as the record it describes:

```tsx
match (Json.parse(Event, `{"kind":"click","time":1700000000000,"x":1,"y":2}`)) {
    Success(Event ev, EventMeta meta) => { handle(ev); };
    Error(string err) => { };
};
```

### Reactivity

Pod types participate in Coi's reactivity system. When you modify a field of a pod type, the entire object is marked as modified:

```tsx
component UserProfile {
    mut User user;
    
    init {
        user = User{"Eve", 22, "eve@example.com"};
    }
    
    def updateEmail(string newEmail) : void {
        user.email = newEmail;  // Marks 'user' as modified
        // View will automatically re-render
    }
    
    view {
        <div>
            <p>Name: {user.name}</p>
            <p>Email: {user.email}</p>
        </div>
    }
}
```

A child component only hears about it when what it's given comes out different. In
`<Badge name={user.name} />`, changing `user.email` leaves `Badge` alone, because `name` is still
equal (`==`) to what it had.

## Enums

Enums define a set of named constants. They can be declared inside components, as shared (accessible from other components), or globally.

### Basic Enums

```tsx
// Inside a component
component App {
    enum Mode {
        Idle,
        Running,
        Paused
    }
    
    mut Mode currentMode = Mode::Idle;
    
    def start() : void {
        currentMode = Mode::Running;
    }
}

// Global enum (outside any component)
enum Status {
    Pending,
    Success,
    Error
}

component Handler {
    mut Status status = Status::Pending;
}
```

### Shared Enums

Shared enums can be accessed from other components using the `ComponentName.EnumName::Value` syntax:

```tsx
component Theme {
    shared enum Mode {
        Light,
        Dark
    }
    
    mut Mode current = Mode::Light;
}

component Settings {
    // Access shared enum from another component
    mut Theme.Mode selectedTheme = Theme.Mode::Dark;
}
```

### Enum Features

- Enums implicitly convert to/from `int` for easy serialization
- Comparison with `==` and `!=` works as expected
- Trailing commas are allowed in enum value lists
- `.size()` returns the number of enum values

```tsx
// Implicit int conversion
mut Mode mode = Mode::Idle;
int modeValue = mode;        // enum -> int
mode = 2;                    // int -> enum

// Get enum size (useful for iteration)
int count = Mode.size();     // returns 3 (Idle, Running, Paused)

// Comparison
if (mode == Mode::Running) {
    // ...
}
```

## Control Flow

### Conditionals

```tsx
if (x > 10) {
    message = "big";
} else {
    message = "small";
}
```

### Ternary Operator

```tsx
// Basic ternary
int max = x > y ? x : y;

// Nested ternary
string sign = n > 0 ? "positive" : n < 0 ? "negative" : "zero";

// In expressions
string msg = count > 0 ? "has items" : "empty";
```

### Match Expression

The `match` expression provides pattern matching against values:

```tsx
enum Status { Pending, Success, Error }

mut Status status = Status::Success;

// Match on enum
string message = match (status) {
    Status::Pending => "Loading...";
    Status::Success => "Done!";
    Status::Error => "Failed";
};
```

Arms support two forms:
- **Shorthand expression arm**: `Pattern => expression;`
- **Block arm**: `Pattern => { ... };`

When a `match` is used as a value (e.g., assigned to a variable or returned), block arms must `yield` a value:

```tsx
string label = match (status) {
    Status::Pending => { 
        System.log("pending");
        yield "Loading...";
    };
    else => "Ready";
};
```

`return`, `break` and `continue` work in an arm too: `return` leaves the function around the `match`, `break` and `continue` act on the loop around it, whether the `match` is a statement or gives a value. An arm that leaves this way needs no `yield`:

```tsx
def count(string text) : int {
    int n = match (Json.parse(Box, text)) {
        Success(Box b, BoxMeta m) => b.n;
        Error(string e) => { return -1; };
    };
    return n * 2;
}
```

When a `match` is used as a statement (side effects only), `yield` is optional:

```tsx
match (status) {
    Status::Pending => {
        System.log("pending");
    };
    else => {
        System.log("ready");
    };
};
```

**Literal patterns:**

```tsx
int code = 404;

string text = match (code) {
    200 => "OK";
    404 => "Not Found";
    500 => "Server Error";
    else => "Unknown";
};
```

**Pod patterns with field binding:**

```tsx
pod Point { float x; float y; }

Point p = Point{3.0, 4.0};

string desc = match (p) {
    Point{x = 0.0, y = 0.0} => "Origin";
    Point{x, y} => "Point at (${x}, ${y})";
};
```

**Default with `else`:**

```tsx
string result = match (value) {
    1 => "one";
    2 => "two";
    else => "other";
};
```

### Loops

Coi supports range-based loops and iterator-based foreach loops.

```tsx
// Range-based (start:end)
for i in 0:10 {
    sum += i;
}

// ForEach (Arrays)
for score in scores {
    total += score;
}

// While: when the count isn't known up front
mut int i = items.size() - 1;
while (i >= 0) {
    if (items[i].done) break;
    i--;
}
```

`break` leaves the loop, `continue` skips to the next round. Prefer `for` when there is a counter or an array: it can't forget the increment.

## Operators

### Arithmetic

```tsx
int sum = a + b;
int diff = a - b;
int prod = a * b;
int quot = a / b;
int mod = a % b;
```

### Comparison

```tsx
if (x == y) { }  // equal
if (x != y) { }  // not equal
if (x < y)  { }  // less than
if (x > y)  { }  // greater than
if (x <= y) { }  // less or equal
if (x >= y) { }  // greater or equal
```

### Logical

```tsx
if (a && b) { }  // and
if (a || b) { }  // or
if (!a) { }      // not
```

### Bitwise

```tsx
int and = a & b;    // bitwise AND
int or = a | b;     // bitwise OR
int xor = a ^ b;    // bitwise XOR
int not = ~a;       // bitwise NOT (complement)
int lsh = a << 2;   // left shift
int rsh = a >> 2;   // right shift
```

**Compound bitwise assignment:**

```tsx
flags &= mask;      // AND assign
flags |= flag;      // OR assign
flags ^= toggle;    // XOR assign
value <<= 1;        // left shift assign
value >>= 1;        // right shift assign
```

### Assignment

```tsx
count += 10;
count -= 5;
count *= 2;
count /= 2;
count++;
count--;
```

### Move Assignment (`:=`)

The move assignment operator `:=` transfers ownership of a value:

```tsx
string original = "Hello";
string moved := original;  // Move original into moved
// original is now invalid and cannot be used
```

## Reference and Move Semantics

Coi supports explicit reference (`&`) and move (`:`) semantics for efficient value passing.

### Reference (`&`)

Pass a reference to allow the callee to read or modify the original value (borrowing):

```tsx
def increment(mut int& value) : void {
    value++;  // Modifies the original
}

mut int count = 0;
increment(&count);  // count is now 1
```

### Move (`:`)

Transfer ownership of a value to the callee. The original variable becomes invalid:

```tsx
def consume(string text) : void {
    // Function owns the string
    System.log(text);
}

string msg = "Hello";
consume(:msg);  // Ownership transferred
// msg cannot be used anymore
```

### No-Copy Types

Some types **cannot be copied** at all - they can only be moved or referenced. These are platform types that represent browser resources:

```tsx
// Platform types that cannot be copied:
// Canvas, DOMElement, Audio, Image, WebSocket, etc.

mut Canvas canvas1 = Canvas.createCanvas("c1", 800.0, 600.0);

// ERROR: Cannot copy
Canvas canvas2 = canvas1;

// OK: Move ownership
Canvas canvas2 := canvas1;  // canvas1 is now invalid

// OK: Reference (& is part of the type declaration)
Canvas& ref = canvas1;  // Both valid

// OK: Fresh value from factory
Canvas canvas3 = Canvas.createCanvas("c3", 400.0, 300.0);
```

This restriction prevents accidental duplication of browser resources and ensures clear ownership.

### Summary

| Syntax | Meaning | Original After Call |
|--------|---------|--------------------|
| `func(value)` | Copy | Valid (unchanged) |
| `func(&value)` | Borrow (reference) | Valid (may be modified) |
| `func(:value)` | Move (transfer ownership) | Invalid |

## Functions

Functions are defined with the `def` keyword:

```tsx
def add(int a, int b) : int {
    return a + b;
}

def greet(string name) : void {
    System.log("Hello, " + name);
}

// Public function (accessible from outside component)
pub def reset() : void {
    count = 0;
}
```

### Top-Level Functions

Functions can also be declared at the top level of a file, outside any component. They take the same parameters as methods (references, function-typed params, generics) and are called by name from components and from other top-level functions:

```tsx
pod Vec2 { float x; float y; }

def len2(Vec2 v) : float {
    return square(v.x) + square(v.y);
}

def square(float n) : float {   // order in the file doesn't matter
    return n * n;
}

def scale(mut Vec2& v, float k) : void {
    v.x = v.x * k;
    v.y = v.y * k;
}

component App {
    mut Vec2 pos = Vec2{3.0, 4.0};
    mut float size = 0.0;

    def grow() : void {
        scale(&pos, 2.0);   // pos is modified, so the view updates
        size = len2(pos);
    }

    view {
        <button onclick={grow}>{size}</button>
    }
}
```

A top-level function only sees its parameters and its own locals. It has no component state, no `emit`, and no lifecycle; referencing any other name is a compile error. To work on component data, pass it in (by `&` reference if the function should modify it).

### A Function Whose Body Is JavaScript (`= js { }`)

A top-level function can be given JavaScript as its body, for a browser API or a library the platform doesn't cover (a payment form, an analytics script, a map). The signature is Coi, the body is assigned as a `js { }` block, and it is called like any other top-level function; the parameters are visible inside by name:

```tsx
def width() : int = js { return window.innerWidth; }

def setTitle(string title, bool shout) : void = js {
    document.title = shout ? title.toUpperCase() : title;
}

// a callback is a function the JavaScript can call, now or later, with a string
def watchOnline(def onChange(string) : void) : void = js {
    addEventListener("online", () => onChange("on"));
    addEventListener("offline", () => onChange("off"));
}

component App {
    mut string net = "on";

    def changed(string state) : void { net = state; }

    mount {
        setTitle("Notes", false);
        watchOnline(&onChange = changed);
    }

    view { <p>{net}</p> }
}
```

- The whole body is JavaScript; a semicolon after the closing brace is fine, not needed. Parameters are `int`, `float`, `bool`, `string`, or a callback `def f(string) : void`. The return type is `void`, `int`, `float` or `bool`, returned with `return` inside the block; a string comes back through a callback, and so does anything that arrives later (an event, a promise's result). Pass JSON for anything bigger and parse it on either side.
- A call runs the body at once and returns its value. A callback may be called any number of times; each call reaches the handler on the next frame, like an event, and the view updates. A callback that is a component's method stops when that component is destroyed, through however many functions it was handed (a message that comes later is dropped); one that is a top-level function lives as long as the page.
- An error thrown in the body is logged on the console and ends that body (a value-returning one returns `0`); the rest of the frame goes on.
- Top-level and module functions only, for now (not a component's methods). `pub def` makes one available to other modules, so a package can wrap a JavaScript library behind a Coi module: `Paddle::open(...)`, `Map::show(...)`.
- Natively (in `coi test`, and while a page is prerendered) there is no page: the function does nothing, returns `0` or `false`, and never calls back.
- The body is JavaScript as the browser runs it. Keep strings and comments well-formed (an unmatched `'` or `"` even in a comment doesn't build), and no `#` at the start of a line.

**Visibility** follows the module rules, like pods and components: a top-level function is module-internal by default, and `pub def` makes it available to other modules. From another module, import the file and call it with the module prefix:

```tsx
// Geometry.coi
module Geometry;

pub pod Point { float x; float y; }

pub def dist2(Point a, Point b) : float {
    return sq(a.x - b.x) + sq(a.y - b.y);
}

def sq(float v) : float {   // internal to Geometry
    return v * v;
}
```

```tsx
// App.coi
import "Geometry.coi";

component App {
    mut float d = 0.0;

    init {
        Geometry::Point a = Geometry::Point(0.0, 0.0);
        Geometry::Point b = Geometry::Point(3.0, 4.0);
        d = Geometry::dist2(a, b);   // ✓ pub
        // Geometry::sq(2.0);        // ✗ Error: 'sq' is not public
    }
}
```

**Name lookup:** inside a component, the component's own method wins over a top-level function with the same name. Rename one of them if you need both.

### Generic Functions

Functions can be generic using type parameters after the function name:

```tsx
def first<T>(T[] items) : T {
    return items[0];
}

def clamp<T>(T val, T lo, T hi) : T {
    return val < lo ? lo : val > hi ? hi : val;
}
```

Type parameters can also be multiple:

```tsx
def makePair<A, B>(A first, B second) : Pair<A, B> {
    return Pair<A, B>{first, second};
}
```

**Rules:**
- Generic function names still follow normal method naming (`lowerCase`)
- Type parameter names are required to start with uppercase
- Generic type arguments are written with angle brackets, like `Type<T>` or `Type<A, B>`

### Function References (Callbacks)

You can store functions in variables using function types.

**State variable syntax (component body):**

```tsx
component EventManager {
    // Function-typed state variables must be mutable
    mut def eventHandler(string) : void = &handleNoop;

    def handleNoop(string msg) : void {
    }
}
```

**Local variable syntax (inside methods):**

```tsx
def run() : void {
    def localHandler(string) : void = &handleMessage;
    localHandler("hello");
}
```

**Method parameter syntax:**

```tsx
pub def onEvent(def handler(string) : void) : void {
    // No '&' needed here: handler is already a function value
    eventHandler = handler;
}
```

#### `&` Rule for Function Names

When assigning a **function name** (method symbol) into a function-typed variable, use `&`:

```tsx
mut def handler(string) : void = &handleNoop;  // ✓
handler = &handleCustom;                        // ✓

mut def bad(string) : void = handleNoop;       // ✗ missing '&'
handler = handleCustom;                        // ✗ missing '&'
```

When assigning a function-typed parameter/variable to another function-typed variable, do **not** use `&`.
`next` is already a function value, so this is a value-to-value assignment:

```tsx
pub def setHandler(def next(string) : void) : void {
    handler = next;   // ✓ copy function value
}
```

## Signals and Listeners

Signals provide component-to-component event delivery without direct method calls.

### Declaring Signals

Declare signals inside a component with `signal`:

```tsx
component Timer {
    pub signal tick(int seconds);
    signal localPulse();

    mut int elapsed = 0;

    def step() : void {
        elapsed += 1;
        emit tick(elapsed);
        emit localPulse();
    }
}
```

- Use `pub signal` when listeners in other modules need access.
- Signal names are typically `lowerCase`, similar to method naming style.

### Emitting Signals

Use `emit` to send a signal event:

```tsx
emit tick(elapsed);
emit dataLoaded(items.size(), source);
```
### Listening to Signals

Use a `listen {}` block in a component to subscribe to another component instance:

```tsx
component Dashboard(mut Timer& timer) {
    mut int lastTick = 0;
    mut bool sawEvenTick = false;

    listen {
        timer.tick => (int seconds) {
            lastTick = seconds;
        }

        timer.tick => (int seconds) {
            sawEvenTick = (seconds % 2) == 0;
        }
    }
}
```

### Page signals

What the page as a whole reports is a signal too: of `System` or `Input`, the platform types that
carry it. A component listens to them in the same block, with the same cleanup when it goes:

```tsx
component Editor {
    mut bool away = false;
    mut float width = 0.0;

    listen {
        System.visibilityChange => (VisibilityChangeEvent v) { away = v.hidden == 1; if (away) save(); }
        Input.keyDown => (KeyDownEvent k) { if (k.key == "Escape") close(); }
        System.windowResize => (WindowResizeEvent r) { width = r.width; }
        System.pointerUp => (PointerUpEvent p) { dragging = false; }   // let go anywhere, even off this component
    }
}
```

| Signal | The listener takes |
|---|---|
| `Input.keyDown`, `Input.keyUp` | `KeyDownEvent` (`keyCode`, `mods`, `repeat`, `key`, `inField`: 1 when a text field had the key) / `KeyUpEvent` (`keyCode`, `mods`, `key`) |
| `System.visibilityChange` | `VisibilityChangeEvent` (`hidden`, `state`): the moment to save |
| `System.pageHide`, `System.pageShow` | `uint8 persisted` |
| `System.online` | `uint8 online` |
| `System.fullscreenChange` | `uint8 on`: the page went fullscreen or left it, Esc included |
| `System.popstate` | `string path`: back or forward, with the path arrived at |
| `System.installState` | `uint8 state`: 0 no install prompt, 1 the browser offers one, 2 installed, 3 no prompt but Share, Add to Home Screen installs it (iPhone, iPad), 4 no prompt but File, Add to Dock does (Safari on a Mac) |
| `System.pointerUp` | `PointerUpEvent` (`pointerId`, `pointerType`, `x`, `y`): a pointer let go anywhere on the page, cancel included |
| `System.windowResize` | `WindowResizeEvent` (`width`, `height`, `dpr`): once at the start, then on every change |
| `System.pageScroll` | `PageScrollEvent` (`left`, `top`): the page's own scroll, at most once a frame |
| `System.pageClick` | `PageClickEvent` (`x`, `y`): a click anywhere, after the element's own handlers |

A signal's name is its event method without the `on` (`System.onVisibilityChange(&h)` is the same
registration, written by hand). Both are forgotten when the component is destroyed, so neither
needs an `unmount`. An unknown name lists the signals the type has.

## Tests

A test sits next to the code it checks, at the top level of any file, and `coi test` runs them
all without a browser:

```tsx
module Slash;

pub pod Entry { string name; string key; }

def choices(string typed) : Entry[] {
    return all().filter(e => e.name.toLower().indexOf(typed, 0) == 0);
}

test "a word's start narrows the menu" {
    expect(choices("co").size() == 2);
    expect(choices("co")[0].name == "Code");
    expect(choices("zz") == []);
}
```

- `test "what it checks" { … }` is a block of ordinary statements with no parameters. It belongs
  to the file's module, so it calls the module's private functions directly; another module's
  functions need `pub` and `Module::name`, as always.
- `expect(condition);` is the check and only works inside a test. The first `expect` that fails
  ends that test; the other tests still run.
- `expect(a == b)` compares values the way `==` always does (pods field by field, arrays element
  by element), so `expect(got == ["a", "b"])` and `expect(p == Point{x = 1, y = 2})` work as written.
- A normal build (`coi build`, `coi dev`) parses the test blocks and leaves them out, so they
  cost the app nothing.
- Tests that outgrow the file go next to it as `Slash.test.coi`, starting with `module Slash;`
  and `import "Slash.coi";`: the same module, so the same access, and the app never imports it.

```bash
coi test                    # every test block under src/
coi test src/model/Merge.coi   # one file (and what it imports)
coi test -V                 # list every test, not only the failures
```

The tests are built into a program for your machine (no WebAssembly, no browser) and run, in
about a second. A failed check prints the test, the file and line, the condition as written and
both sides of a comparison as JSON:

```
  ✗ Slash: a word's start narrows the menu
    src/workspace/Slash.coi:14  expect(choices("co").size() == 2)
      left   3
      right  2

  ✗ 1 of 12 failed in 0.8s
```

`coi test` exits with 1 when a test fails, for a script or CI.

### Testing a component

`mount` puts a component on a page of the test's own, kept in memory with no browser. Elements
are found by CSS selector, and clicks and typing reach the component's handlers as in a browser:

```tsx
module Counter;
import "Counter.coi";

test "save counts up" {
    Mounted m = mount(Counter(start = 2));
    m.click(".save");
    expect(m.text(".count") == "3");
    m.fill(".name", "Ada");
    expect(m.text(".hello") == "Hi Ada");
    expect(m.count("li") == 0);
}
```

- `mount(Counter())` builds the component as `Counter(...)` does in code, props included, and
  renders it. Each test starts on an empty page. Props go by name, any left out keep their
  defaults (a callback left out does nothing), and a reference prop takes the test's own variable:
  `mut Note[] notes = []; mount(List(title = "Week", &notes = notes))`.
- Actions: `click(sel)` (bubbles to the ancestors' handlers; a checkbox flips), `press(sel)` (a
  mouse press: `onpointerdown`, then `onpointerup`, no click), `fill(sel, text)`
  (sets the value, then `oninput`), `select(sel, value)` and `check(sel)` / `uncheck(sel)` (then
  `onchange`), `key(sel, keyCode)` (`onkeydown`).
- Reading: `text(sel)` (all the text inside), `attr(sel, name)`, `has(sel)`, `count(sel)`, and
  `html()` for the whole page.
- Selectors: tag, `#id`, `.class`, `[attr]`, `[attr=value]`, `:first-child`, `:last-child`,
  `:nth-child(n)`, `:not(...)`, descendant, `>` and `,`. An action
  or `text`/`attr` on a selector nothing matches fails the test there and prints the page.

Other browser calls (storage, fetch, canvas, timers) do nothing and return nothing in a test;
`System.log` prints, to see what a test is looking at.
There is no layout either: sizes and positions read as 0. Keep what depends on those for a
browser.

A test can't hold a callback of its own or call a component's methods, so to check what a
component tells its parent, or what its `pub def`s do, mount a small parent written in the test
file: it builds the component, calls its methods from buttons, and shows what it heard.

```tsx
component Host {
    mut Toast toast = Toast(&undone);
    mut string heard = "";
    def undone(string id) : void { heard = id; }
    def trashed() : void { toast.show("Moved to trash", "n1"); }
    view {
        <div>
            <button class="trash" onclick={trashed}>t</button>
            <p class="heard">{heard}</p>
            <{toast} />
        </div>
    }
}

test "undo hands back the id" {
    Mounted m = mount(Host());
    m.click(".trash");
    m.click(".toast .undo");
    expect(m.text(".heard") == "n1");
}
```

## Next Steps

- [Components](components.md) — Component syntax, lifecycle, props
- [View Syntax](view-syntax.md) — JSX-like templates, conditionals, loops
- [Styling](styling.md) — Scoped and global CSS
