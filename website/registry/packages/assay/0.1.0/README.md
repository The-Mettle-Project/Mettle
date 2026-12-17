# Assay

Assay is a small typed scripting language for Mettle programs. A script replaces functions the
host marks open, reads and stores fields of host structs and calls functions the host gives it,
on x86-64, riscv64 and riscv32.

## Add it with mbuild

In your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep("assay", "v0.1.0");
}
```

A host then needs one line, `import "assay";`.

## Example

`main.mettle`:

```mettle
import "std/io";
import "assay";

@shape struct Order {
  items: int64;
  cents: int64;
}

@open fn price(o: Order*) -> int64 {
  return o.items * o.cents;
}

fn main() -> int32 {
  var m: Assay = assay_new(256, 16);
  assay_shape(&m, Order__shape());
  assay_open(&m, price__open());
  var o: Order = { items: 12, cents: 250 };
  println("shipped price: {price(&o)}");
  assay_load(&m, "sale.as", import_str "sale.as");
  println("with sale.as: {price(&o)}");
  return 0;
}
```

`sale.as`:

```mettle
fn price(o: Order*) -> int64 {
  var total: int64 = o.items * o.cents;
  if (o.items >= 10) {
    return total - total / 10;
  }
  return total;
}
```

```text
shipped price: 3000
with sale.as: 2700
```

The [guide](docs/guide.md) explains the language and the host side, the
[reference](docs/reference.md) lists every call, and [examples](examples) holds four hosts.

## License

Apache-2.0, in [LICENSE](LICENSE). The design of
[Lepton-Lang](https://github.com/DrkWithT/Lepton-Lang) by DrkWithT inspired Assay.
