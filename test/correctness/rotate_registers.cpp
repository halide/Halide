#include "Halide.h"
#include <iostream>
#include <sstream>
#include <stdio.h>

using namespace Halide;
using namespace Halide::Internal;

// A compact trace of every access to the allocation "f", in program order.
// Moves made by rotation appear as "f[dst] <- f[src]".
class Trace : public IRVisitor {
    using IRVisitor::visit;

    std::map<std::string, std::string> slot_lets;

    static std::string index(const Expr &e) {
        std::ostringstream s;
        const Ramp *r = e.as<Ramp>();
        if (r && is_const(r->base) && is_const_one(r->stride)) {
            int64_t b = *as_const_int(r->base);
            s << b << ".." << b + r->lanes - 1;
        } else {
            s << e;
        }
        return s.str();
    }

    void visit(const Load *op) override {
        IRVisitor::visit(op);
        if (op->name == "f") {
            out << "load f[" << index(op->index) << "] ";
        }
    }

    void visit(const Shuffle *op) override {
        bool of_f = true;
        for (const Expr &v : op->vectors) {
            const Load *l = v.as<Load>();
            of_f &= l && l->name == "f";
        }
        if (!of_f) {
            IRVisitor::visit(op);
            return;
        }
        out << "load shuffle(";
        for (const Expr &v : op->vectors) {
            out << "f[" << index(v.as<Load>()->index) << "] ";
        }
        out << ":";
        for (int i : op->indices) {
            out << " " << i;
        }
        out << ") ";
    }

    void visit(const Store *op) override {
        const Variable *v = op->value.as<Variable>();
        if (op->name == "f" && v && slot_lets.count(v->name)) {
            out << "f[" << index(op->index) << "] <- f[" << slot_lets[v->name] << "] ";
            return;
        }
        IRVisitor::visit(op);
        if (op->name == "f") {
            out << "store f[" << index(op->index) << "] ";
        }
    }

    void visit(const LetStmt *op) override {
        const Load *l = op->value.as<Load>();
        if (l && l->name == "f") {
            slot_lets[op->name] = index(l->index);
            op->body.accept(this);
        } else {
            IRVisitor::visit(op);
        }
    }

    void visit(const For *op) override {
        out << "for " << op->name << " { ";
        IRVisitor::visit(op);
        out << "} ";
    }

public:
    std::ostringstream out;
};

std::string trace(const Stmt &s) {
    Trace t;
    s.accept(&t);
    std::string result = t.out.str();
    return result.substr(0, result.size() - 1);
}

Expr var(const std::string &name) {
    return Variable::make(Int(32), name);
}

Expr load(const std::string &buf, const Expr &index) {
    return Load::make(Int(32).with_lanes(index.type().lanes()), buf, index);
}

Stmt serial(const std::string &name, const Expr &min, const Expr &max, const Stmt &body) {
    return For::make(name, min, max, ForType::Serial, Partition::Auto, DeviceAPI::None, body);
}

Stmt allocate(const std::vector<Expr> &extents, const Stmt &body) {
    return Allocate::make("f", Int(32), MemoryType::Register, extents, const_true(), body);
}

int check(const char *name, const Stmt &s, const std::string &expected) {
    Stmt rotated = rotate_registers(s);
    std::string actual = trace(rotated);
    if (actual != expected) {
        printf("%s:\n"
               "  expected: %s\n"
               "  actual:   %s\n",
               name, expected.c_str(), actual.c_str());
        std::cout << rotated << "\n";
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    Expr x = var("x"), y = var("y"), n = var("n");
    int failures = 0;

    {
        // A window of three scalars. Each iteration stores the newest value
        // and loads it and the two before it, then everything moves down one
        // slot.
        Stmt body = Block::make(Store::make("f", load("in", x), x % 3),
                                Store::make("out",
                                            load("f", x % 3) +
                                                load("f", (x + 2) % 3) +
                                                load("f", (x + 1) % 3),
                                            x));
        failures += check("Scalar window", allocate({3}, serial("x", 0, n, body)),
                          "for x { store f[0] load f[0] load f[2] load f[1] f[0] <- f[1] f[1] <- f[2] f[2] <- f[0] }");
    }

    {
        // Each y iteration runs x twice, leaving the window rotated by two,
        // which must be undone before the next y iteration.
        Stmt body = Block::make(Store::make("f", load("in", x), x % 3),
                                Store::make("out", load("f", x % 3) + load("f", (x + 2) % 3), x));
        Stmt inner = serial("x", 0, 1, body);
        failures += check("Restoring", allocate({3}, serial("y", 0, n, inner)),
                          "for y { for x { store f[0] load f[0] load f[2] f[0] <- f[1] f[1] <- f[2] f[2] <- f[0] } f[0] <- f[1] f[1] <- f[2] f[2] <- f[0] }");
    }

    {
        // As above, but each y iteration starts x where the last one left off.
        // x's rotation is undone after its loop, and then y applies its own.
        Stmt body = Block::make(Store::make("f", load("in", x), x % 3),
                                Store::make("out", load("f", x % 3) + load("f", (x + 2) % 3), x));
        Stmt inner = serial("x", y * 2, y * 2 + 1, body);
        failures += check("Carried", allocate({3}, serial("y", 0, n, inner)),
                          "for y { for x { store f[0] load f[0] load f[2] f[0] <- f[1] f[1] <- f[2] f[2] <- f[0] } f[0] <- f[1] f[1] <- f[2] f[2] <- f[0] f[0] <- f[2] f[1] <- f[0] f[2] <- f[1] }");
    }

    {
        // A vectorized window of two vectors. Rotation moves whole vectors.
        Expr cur = Ramp::make(x * 4, 1, 4) % Broadcast::make(8, 4);
        Expr prev = Ramp::make(x * 4 + 4, 1, 4) % Broadcast::make(8, 4);
        Stmt body = Block::make(Store::make("f", load("in", Ramp::make(x * 4, 1, 4)), cur),
                                Store::make("out", load("f", cur) + load("f", prev), Ramp::make(x * 4, 1, 4)));
        failures += check("Vectorized", allocate({8}, serial("x", 0, n, body)),
                          "for x { store f[0..3] load f[0..3] load f[4..7] f[0..3] <- f[4..7] f[4..7] <- f[0..3] }");
    }

    {
        // A vector load that straddles the two stored vectors becomes a
        // shuffle of whole-vector loads.
        Expr cur = Ramp::make(x * 4, 1, 4) % Broadcast::make(8, 4);
        Expr straddling = Ramp::make(x * 4 + 7, 1, 4) % Broadcast::make(8, 4);
        Stmt body = Block::make(Store::make("f", load("in", Ramp::make(x * 4, 1, 4)), cur),
                                Store::make("out", load("f", straddling), Ramp::make(x * 4, 1, 4)));
        failures += check("Straddling", allocate({8}, serial("x", 0, n, body)),
                          "for x { store f[0..3] load shuffle(f[4..7] f[0..3] : 3 4 5 6) f[0..3] <- f[4..7] f[4..7] <- f[0..3] }");
    }

    {
        // Folded in two dimensions. x rotates the inner digit and y the outer.
        Expr cur = x % 2 + (y % 3) * 2;
        Expr above = x % 2 + ((y + 2) % 3) * 2;
        Stmt body = Block::make(Store::make("f", load("in", x + y * 2), cur),
                                Store::make("out", load("f", cur) + load("f", above), x + y * 2));
        Stmt inner = serial("x", 0, 1, body);
        failures += check("Two digits", allocate({2, 3}, serial("y", 0, n, inner)),
                          "for y { for x { store f[0] load f[0] load f[4] f[0] <- f[1] f[1] <- f[0] f[2] <- f[3] f[3] <- f[2] f[4] <- f[5] f[5] <- f[4] } f[0] <- f[2] f[1] <- f[3] f[2] <- f[4] f[3] <- f[5] f[4] <- f[0] f[5] <- f[1] }");
    }

    {
        // The x loop leaves the window rotated by an amount that depends on
        // n, so it can't be undone with constant moves.
        Stmt body = Block::make(Store::make("f", load("in", x), x % 3),
                                Store::make("out", load("f", x % 3) + load("f", (x + 2) % 3), x));
        Stmt inner = serial("x", 0, n, body);
        failures += check("Symbolic restore", allocate({3}, serial("y", 0, n, inner)),
                          "for y { for x { store f[(x % 3)] load f[(x % 3)] load f[((x + 2) % 3)] } }");
    }

    {
        // An index that isn't a function of the loop variables.
        Stmt body = Block::make(Store::make("f", load("in", x), load("idx", x) % 3),
                                Store::make("out", load("f", x % 3), x));
        failures += check("Data-dependent", allocate({3}, serial("x", 0, n, body)),
                          "for x { store f[((int32)idx[x] % 3)] load f[(x % 3)] }");
    }

    if (failures) {
        return 1;
    }
    printf("Success!\n");
    return 0;
}
