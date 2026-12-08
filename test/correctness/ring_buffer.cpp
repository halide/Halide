#include "Halide.h"

using namespace Halide;

int main(int argc, char **argv) {
    if (get_jit_target_from_environment().arch == Target::WebAssembly) {
        printf("[SKIP] WebAssembly does not support async() yet.\n");
        return 0;
    }

    // Double-buffer a tile of producer computed as async.
    {
        Func producer("producer"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer(x, y) = x + y;
        consumer(x, y) = producer(x - 1, y - 1) + producer(x, y) + producer(x + 1, y + 1);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 3 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Double-buffer a tile of producer computed as async, but the storage moved to the outside.
    {
        Func producer("producer"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer(x, y) = x + y;
        consumer(x, y) = producer(x - 1, y - 1) + producer(x, y) + producer(x + 1, y + 1);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage_root()
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 3 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Double-buffer a tile of producer computed as async with multiple intermediate consumers.
    {
        Func producer("producer"), consumer("consumer"), interm1("interm1"), interm2("interm2"), interm3("interm3");
        Var x, y, xo, yo, xi, yi;

        producer(x, y) = x + y;
        interm1(x, y) = producer(x - 1, y - 1);
        interm2(x, y) = producer(x, y);
        interm3(x, y) = producer(x + 1, y + 1);

        consumer(x, y) = interm1(x, y) + interm2(x, y) + interm3(x, y);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        interm1
            .compute_at(consumer, xo);
        interm2
            .compute_at(consumer, xo);
        interm3
            .compute_at(consumer, xo);

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 3 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Double-buffer a tile of producer computed as async with multiple intermediate consumers and output consumer.
    {
        Func producer("producer"), consumer("consumer"), interm1("interm1"), interm2("interm2"), interm3("interm3");
        Var x, y, xo, yo, xi, yi;

        producer(x, y) = x + y;
        interm1(x, y) = producer(x - 1, y - 1);
        interm2(x, y) = producer(x, y);
        interm3(x, y) = producer(x + 1, y + 1);

        consumer(x, y) = interm1(x, y) + interm2(x, y) + interm3(x, y) + producer(x, y + 2);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        interm1
            .compute_at(consumer, xo);
        interm2
            .compute_at(consumer, xo);
        interm3
            .compute_at(consumer, xo);

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 3 * (x + y) + x + y + 2;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two async producers with double buffering and one consumer.
    {
        Func producer1("producer1"), producer2("producer2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = x * y;
        consumer(x, y) = producer1(x - 1, y - 1) + producer2(x, y) + producer1(x + 1, y + 1);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer1
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();
        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y) + x * y;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two async producers with double buffering at different storage levels and one consumer.
    {
        Func producer1("producer1"), producer2("producer2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = x * y;
        consumer(x, y) = producer1(x - 1, y - 1) + producer2(x, y) + producer1(x + 1, y + 1);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);

        producer1
            .compute_at(consumer, xo)
            .hoist_storage_root()
            .ring_buffer(2)
            .async();

        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y) + x * y;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two async producers with ring buffers and two consumers.
    {
        Func producer1("producer1"), producer2("producer2"), interm1("interm1"), interm2("interm2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = x + y;
        interm1(x, y) = producer1(x - 1, y + 1) + producer2(x, y);
        interm2(x, y) = producer1(x, y) + producer2(x + 1, y - 1);
        consumer(x, y) = interm1(x, y) + interm2(x, y);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);

        interm1
            .compute_at(consumer, xo);

        interm2
            .compute_at(consumer, xo);

        // Extents for ring_buffer() below are random to test various cases.
        producer1
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(5)
            .async();

        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 4 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Three async producers with ring buffers and two consumers.
    {
        Func producer1("producer1"), producer2("producer2"), producer3("producer3");
        Func interm1("interm1"), interm2("interm2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = x + y;
        producer3(x, y) = x * y;
        interm1(x, y) = producer1(x - 1, y + 1) + producer2(x, y) + producer3(x - 1, y - 1);
        interm2(x, y) = producer1(x, y) + producer2(x + 1, y - 1) + producer3(x + 1, y + 1);
        consumer(x, y) = interm1(x, y) + interm2(x, y);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);

        interm1
            .compute_at(consumer, xo);

        interm2
            .compute_at(consumer, xo)
            // Let's hoist storage of this consumer to make it more complicated.
            .hoist_storage(consumer, yo);

        // Extents for ring_buffer() below are random to test various cases.
        producer1
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(3)
            .async();

        producer3
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(4)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 4 * (x + y) + ((x - 1) * (y - 1)) + ((x + 1) * (y + 1));
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two non-async ring-buffered producers and two consumers.
    {
        Func producer1("producer1"), producer2("producer2"), producer3("producer3");
        Func interm1("interm1"), interm2("interm2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = x + y;
        producer3(x, y) = x * y;
        interm1(x, y) = producer1(x - 1, y + 1) + producer2(x, y) + producer3(x - 1, y - 1);
        interm2(x, y) = producer1(x, y) + producer2(x + 1, y - 1) + producer3(x + 1, y + 1);
        consumer(x, y) = interm1(x, y) + interm2(x, y);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);

        interm1
            .compute_at(consumer, xo);

        interm2
            .compute_at(consumer, xo)
            // Let's hoist storage of this consumer to make it more complicated.
            .hoist_storage(consumer, yo);

        // Extents for ring_buffer() below are random to test various cases.
        producer1
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(3);

        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2);

        producer3
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(4);

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 4 * (x + y) + ((x - 1) * (y - 1)) + ((x + 1) * (y + 1));
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Chain of two async double-buffered producers and consumer.
    {
        Func producer1("producer1"), producer2("producer2"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer1(x, y) = x + y;
        producer2(x, y) = producer1(x, y) + x * y;
        consumer(x, y) = producer2(x, y) * 2;

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer1
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        producer2
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y + x * y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Async ring-buffered producer with an update definition.
    {
        Func producer("producer"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;
        RDom r(0, 3);

        producer(x, y) = x + y;
        producer(x, y) += r;
        consumer(x, y) = producer(x, y) * 2;

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(2)
            .async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y + 3);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Async producers with ring buffers of various sizes.
    for (int ring : {1, 3}) {
        Func producer("producer"), consumer("consumer");
        Var x, y, xo, yo, xi, yi;

        producer(x, y) = x + y;
        consumer(x, y) = producer(x - 1, y) + producer(x + 1, y);

        consumer
            .compute_root()
            .tile(x, y, xo, yo, xi, yi, 4, 4, TailStrategy::RoundUp);
        producer
            .compute_at(consumer, xo)
            .hoist_storage(consumer, yo)
            .ring_buffer(ring)
            .async();

        for (int i = 0; i < 20; i++) {
            Buffer<int> out = consumer.realize({128, 128});

            out.for_each_element([&](int x, int y) {
                int correct = 2 * (x + y);
                if (out(x, y) != correct) {
                    printf("ring_buffer(%d): out(%d, %d) = %d instead of %d\n",
                           ring, x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    // An async producer nested inside an async ring-buffered producer.
    {
        Func inner("inner"), producer("producer"), consumer("consumer");
        Var x, y, yo, yi;

        inner(x, y) = x + y;
        producer(x, y) = inner(x, y + 1);
        consumer(x, y) = producer(x - 1, y - 1);

        consumer.compute_root().split(y, yo, yi, 2);
        producer
            .compute_at(consumer, yo)
            .hoist_storage_root()
            .ring_buffer(1)
            .async();
        inner
            .compute_at(producer, y)
            .store_at(consumer, yo)
            .async();

        Buffer<int> out = consumer.realize({16, 16});

        out.for_each_element([&](int x, int y) {
            int correct = x + y - 1;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // An async ring-buffered producer whose footprint shrinks on the last
    // iteration. The ring slots must not overlap.
    {
        Func producer("producer"), consumer("consumer");
        Var x, y, yo, yi;

        producer(x, y) = x + y;
        consumer(x, y) = producer(x, y) + producer(x, y + 3);

        consumer.compute_root().split(y, yo, yi, 3, TailStrategy::GuardWithIf);
        producer
            .compute_at(consumer, yo)
            .hoist_storage_root()
            .ring_buffer(3)
            .async();

        for (int i = 0; i < 20; i++) {
            Buffer<int> out = consumer.realize({16, 5});

            out.for_each_element([&](int x, int y) {
                int correct = 2 * (x + y) + 3;
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n",
                           x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    {
        // Ring buffer with no loops between the hoisted storage and the compute_at level.
        Func f0("f0"), f3("f3"), f4("f4"), f6("f6");
        Var x("x"), y("y");
        f0(x, y) = x + 2 * y;
        f3(x, y) = f0(x, y);
        f4(x, y) = f3(x, y - 1);
        f6(x, y) = f4(x, y - 1);

        f4.compute_at(f6, y);
        f3.compute_at(f4, y).hoist_storage(f6, y).ring_buffer(2);
        f0.compute_root();

        Buffer<int> out = f6.realize({16, 8});
        out.for_each_element([&](int x, int y) {
            int correct = x + 2 * (y - 2);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // An async ring-buffered producer computed inside a guarded loop that
    // only runs one iteration in four. Consecutive realizations must use
    // distinct slots.
    {
        Func producer("producer"), mid("mid"), consumer("consumer");
        Var x, y, yo, yi;

        producer(x, y) = x + y;
        mid(x, y) = producer(x - 1, y) + producer(x + 1, y);
        consumer(x, y) = mid(x, y);

        mid.compute_at(consumer, y).split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        producer.compute_at(mid, yi).hoist_storage_root().ring_buffer(2).async();

        for (int i = 0; i < 20; i++) {
            Buffer<int> out = consumer.realize({128, 128});

            out.for_each_element([&](int x, int y) {
                int correct = 2 * (x + y);
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n",
                           x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    // An async ring-buffered producer computed inside a loop whose min shifts
    // back on the last outer iteration.
    {
        Func producer("producer"), mid("mid"), consumer("consumer");
        Var x, y, yo, yi;

        producer(x, y) = x + y;
        mid(x, y) = producer(x - 1, y) + producer(x + 1, y);
        consumer(x, y) = mid(x, y);

        consumer.split(y, yo, yi, 3, TailStrategy::ShiftInwards);
        mid.compute_at(consumer, yo);
        producer.compute_at(mid, y).hoist_storage_root().ring_buffer(2).async();

        for (int i = 0; i < 20; i++) {
            Buffer<int> out = consumer.realize({128, 128});

            out.for_each_element([&](int x, int y) {
                int correct = 2 * (x + y);
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n",
                           x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    // An async ring-buffered producer computed inside an async consumer.
    {
        Func producer("producer"), mid("mid"), consumer("consumer");
        Var x, y, yo, yi;

        producer(x, y) = x + y;
        mid(x, y) = producer(x, y - 1) * 2;
        consumer(x, y) = mid(x + 1, y + 1);

        mid.compute_at(consumer, x).async();
        producer.compute_at(mid, y).hoist_storage_root().ring_buffer(2).async();

        for (int i = 0; i < 20; i++) {
            Buffer<int> out = consumer.realize({32, 32});

            out.for_each_element([&](int x, int y) {
                int correct = 2 * (x + y + 1);
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n",
                           x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    printf("Success!\n");
    return 0;
}
