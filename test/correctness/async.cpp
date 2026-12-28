#include "Halide.h"

#include <thread>
#include <vector>

using namespace Halide;

extern "C" HALIDE_EXPORT_SYMBOL int expensive(int x) {
    float f = 3.0f;
    for (int i = 0; i < (1 << 10); i++) {
        f = sqrtf(sinf(cosf(f)));
    }
    if (f < 0) return 3;
    return x;
}
HalideExtern_1(int, expensive, int);

int main(int argc, char **argv) {
    if (get_jit_target_from_environment().arch == Target::WebAssembly) {
        printf("[SKIP] WebAssembly does not support async() yet.\n");
        return 0;
    }

    // Basic compute-root async producer
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        consumer(x, y) = expensive(producer(x - 1, y - 1) + producer(x + 1, y + 1));
        consumer.compute_root();
        producer.compute_root().async();

        Buffer<int> out = consumer.realize({16, 16});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over a single variable
    {
        Func producer, consumer;
        Var x, y;

        producer(x) = expensive(x);
        consumer(x) = expensive(producer(x) + producer(x - 1));
        consumer.compute_root();
        producer.store_root().fold_storage(x, 8).compute_at(consumer, x).async();

        Buffer<int> out = consumer.realize({16});

        out.for_each_element([&](int x) {
            int correct = 2 * x - 1;
            if (out(x) != correct) {
                printf("out(%d) = %d instead of %d\n",
                       x, out(x), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over a single variable, but flipped
    {
        Func producer, consumer;
        Var x, y;

        producer(x) = expensive(x);
        consumer(x) = expensive(producer(-x) + producer(-x + 1));
        consumer.compute_root();
        producer.store_root().fold_storage(x, 8, false).compute_at(consumer, x).async();

        Buffer<int> out = consumer.realize({16});

        out.for_each_element([&](int x) {
            int correct = -2 * x + 1;
            if (out(x) != correct) {
                printf("out(%d) = %d instead of %d\n",
                       x, out(x), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over y
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        consumer(x, y) = expensive(producer(x - 1, y - 1) + producer(x + 1, y + 1));
        consumer.compute_root();
        // Producer can run 5 scanlines ahead
        producer.store_root().fold_storage(y, 8).compute_at(consumer, y).async();

        Buffer<int> out = consumer.realize({16, 16});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding over x and y, folding over y
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        consumer(x, y) = expensive(producer(x - 1, y - 1) + producer(x + 1, y + 1));
        consumer.compute_root();
        // Producer can still run 5 scanlines ahead
        producer.store_root().fold_storage(y, 8).compute_at(consumer, x).async();

        Buffer<int> out = consumer.realize({16, 16});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding over x, folding over x and y. Folding over multiple
    // dimensions implies separate semaphores for each dimension
    // folded to prevent clobbering along each axis. The outer
    // semaphore never actually does anything, because the inner
    // semaphore stops it from getting that far ahead.
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        // No longer a stencil in y, so that multiple dimensions can be folded
        consumer(x, y) = expensive(producer(x - 1, y) + producer(x + 1, y));
        consumer.compute_root();
        // Producer can run 5 pixels ahead within each scanline, also
        // give it some slop in y so it can run ahead to do the first
        // few pixels of the next scanline while the producer is still
        // chewing on the previous one.

        // The producer doesn't run into the new scanline as much as
        // it could, because we're sharing one semaphore for x in
        // between the two scanlines, so we're a little conservative.
        producer.store_root().fold_storage(x, 8).fold_storage(y, 2).compute_at(consumer, x).async();

        Buffer<int> out = consumer.realize({16, 16});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Multiple async producers at root.
    {
        Func producer_1;
        Func producer_2;
        Func consumer;
        Var x, y;

        producer_1(x, y) = x;
        producer_2(x, y) = y;
        // Use different stencils to get different fold factors.
        consumer(x, y) = (producer_1(x - 1, y) + producer_1(x + 1, y) +
                          producer_2(x - 2, y) + producer_2(x + 2, y));

        producer_1.compute_root().async();
        producer_2.compute_root().async();

        Buffer<int> out = consumer.realize({16, 16});
        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Multiple async producers inside an outer parallel for loop
    {
        Func producer_1;
        Func producer_2;
        Func consumer;
        Var x, y;

        producer_1(x, y) = x;
        producer_2(x, y) = y;
        consumer(x, y) = (producer_1(x - 1, y) + producer_1(x + 1, y) +
                          producer_2(x - 2, y) + producer_2(x + 2, y));

        producer_1.compute_at(consumer, y).async();
        producer_2.compute_at(consumer, y).async();
        consumer.parallel(y);

        Buffer<int> out = consumer.realize({16, 16});
        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // An async producer inside two nested parallel loops. Tasks of the inner
    // loop of one outer iteration may hold thread reservations that another
    // outer iteration gave up when it finished.
    {
        Func producer, consumer;
        Var x, y, z;

        producer(x, y, z) = x + y + z;
        consumer(x, y, z) = producer(x, y, z) * 2;

        producer.compute_at(consumer, y).async();
        consumer.parallel(z).parallel(y);

        for (int i = 0; i < 100; i++) {
            Buffer<int> out = consumer.realize({4, 4, 4});
            out.for_each_element([&](int x, int y, int z) {
                int correct = 2 * (x + y + z);
                if (out(x, y, z) != correct) {
                    printf("out(%d, %d, %d) = %d instead of %d\n",
                           x, y, z, out(x, y, z), correct);
                    exit(1);
                }
            });
        }
    }

    // Multiple async producers inside an outer parallel for loop
    // with sliding within the inner serial loop
    {
        Func producer_1;
        Func producer_2;
        Func consumer;
        Var x, y;

        producer_1(x, y) = expensive(x);
        producer_2(x, y) = expensive(y);
        // Use different stencils to get different fold factors.
        consumer(x, y) = expensive((producer_1(x - 1, y) + producer_1(x + 1, y) +
                                    producer_2(x - 2, y) + producer_2(x + 2, y)));

        producer_1.compute_at(consumer, x).store_at(consumer, y).async();
        producer_2.compute_at(consumer, x).store_at(consumer, y).async();
        consumer.parallel(y);

        Buffer<int> out = consumer.realize({16, 16});
        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Nested asynchronous tasks.
    {
        Func f0, f1, f2;
        Var x, y;

        f0(x, y) = x + y;
        f1(x, y) = f0(x - 1, y - 1) + f0(x + 1, y + 1);
        f2(x, y) = f1(x - 1, y - 1) + f1(x + 1, y + 1);

        f2.compute_root();
        f1.compute_at(f2, y).async();
        f0.compute_at(f1, x).async();

        Buffer<int> out = f2.realize({16, 16});
        out.for_each_element([&](int x, int y) {
            int correct = 4 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Nested asynchronous tasks inside a parallel loop with a
    // GuardWithIf tail, so the two branches of the loop body need
    // different numbers of threads.
    {
        Func f0, f1, f2, f3;
        Var x, y, xo, xi;

        f0(x, y) = x + y;
        f1(x, y) = f0(x - 1, y - 1) + f0(x + 1, y);
        f2(x, y) = f1(x + 1, y - 1);
        f3(x, y) = f2(x + 1, y - 1);

        f3.split(x, xo, xi, 2, TailStrategy::GuardWithIf).parallel(xo);
        f2.compute_at(f3, xo).async();
        f1.compute_at(f2, x).store_at(f2, y).async();

        Buffer<int> out = f3.realize({5, 4});
        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y) - 1;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two async producer-consumer pairs over x in a producer-consumer
    // relationship over y.
    {
        Func producer_1;
        Func consumer_1;
        Func producer_2;
        Func consumer_2;

        Var x, y;

        producer_1(x, y) = x + y;
        consumer_1(x, y) = producer_1(x - 1, y) + producer_1(x + 1, y);
        producer_2(x, y) = consumer_1(x, y - 1) + consumer_1(x, y + 1);
        consumer_2(x, y) = producer_2(x - 1, y) + producer_2(x + 1, y);

        consumer_2.compute_root();
        producer_2.store_at(consumer_2, y).compute_at(consumer_2, x).async();
        consumer_1.store_root().compute_at(consumer_2, y).async();
        producer_1.store_at(consumer_2, y).compute_at(consumer_1, x).async();

        Buffer<int> out = consumer_2.realize({16, 16});
        out.for_each_element([&](int x, int y) {
            int correct = 8 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over y, with a non-constant amount of stuff
    // to acquire/release in the folding semaphore.
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        consumer(x, y) = expensive(producer(x - 1, min(y - 1, 15)) + producer(x + 1, min(y + 1, 17)));
        consumer.compute_root();
        producer.store_root().fold_storage(y, 8).compute_at(consumer, y).async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = (x - 1 + std::min(y - 1, 15)) + (x + 1 + std::min(y + 1, 17));
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over y, with a non-constant amount of stuff
    // to acquire/release in the folding semaphore, and a flip in y
    // (the footprint marches monotonically up the image instead of
    // monotonically down the image).
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        consumer(x, y) = expensive(producer(x - 1, -min(y - 1, 15)) + producer(x + 1, -min(y + 1, 17)));
        consumer.compute_root();
        producer.store_root().fold_storage(y, 8, false).compute_at(consumer, y).async();

        Buffer<int> out = consumer.realize({128, 128});

        out.for_each_element([&](int x, int y) {
            int correct = (x - 1 - std::min(y - 1, 15)) + (x + 1 - std::min(y + 1, 17));
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Downsample by 2x in y with sliding and folding over y
    {
        Func producer, consumer;
        Var x, y;

        producer(x, y) = x + y;
        // Use a lousy [1 1 1 1] downsampling kernel
        consumer(x, y) = producer(x, 2 * y - 1) + producer(x, 2 * y) + producer(x, 2 * y + 1) + producer(x, 2 * y + 2);
        consumer.compute_root();
        producer.store_root().fold_storage(y, 8).compute_at(consumer, y).async();

        Buffer<int> out = consumer.realize({16, 64});

        out.for_each_element([&](int x, int y) {
            int correct = 4 * x + 8 * y + 2;
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Downsample by 1.5x in y with sliding and folding over y
    {
        Func producer, producer_up, consumer;
        Var x, y;

        producer(x, y) = x + y;
        // Use a dyadic filter equivalent to upsampling by 2x with
        // nearest neighbor then downsampling by 3x with a [1 2 3 2 1]
        // kernel.
        consumer(x, y) = select(y % 2 == 0,
                                (1 * producer(x, 3 * (y / 2) - 1) +
                                 5 * producer(x, 3 * (y / 2) + 0) +
                                 3 * producer(x, 3 * (y / 2) + 1)),
                                (3 * producer(x, 3 * (y / 2) + 1) +
                                 5 * producer(x, 3 * (y / 2) + 2) +
                                 1 * producer(x, 3 * (y / 2) + 3)));

        consumer.compute_root().align_bounds(y, 2).unroll(y, 2);
        producer.store_root().fold_storage(y, 8).compute_at(consumer, y).async();

        Buffer<int> out = consumer.realize({256, 256});

        out.for_each_element([&](int x, int y) {
            // Write it out as a 2x upsample followed by a [1 2 3
            // 2 1] downsample to check correctness and also my
            // math:
            int correct = (9 * x +
                           ((3 * y - 1) >> 1) +
                           2 * ((3 * y) >> 1) +
                           3 * ((3 * y + 1) >> 1) +
                           2 * ((3 * y + 2) >> 1) +
                           ((3 * y + 3) >> 1));
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Sliding and folding over a split loop whose tail shrinks the
    // footprint. The fold's semaphore is used once per outer loop
    // iteration, so it must be released exactly as much as it is acquired.
    {
        Func input, producer, consumer;
        Var x, y, yo, yi;

        input(x, y) = x + y;
        producer(x, y) = input(x, y - 1) + input(x, y + 1);
        consumer(x, y) = producer(x, y);

        input.compute_root();
        consumer.split(y, yo, yi, 2).reorder(yi, yo, x);
        producer.store_root().compute_at(consumer, yi).async();

        Buffer<int> out = consumer.realize({32, 39});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Computing other stages at the outermost var of an async stage
    // should include it in the async block.
    {
        Func producer, producer_friend, consumer;
        Var x, y;

        producer_friend(x, y) = x + y;
        producer(x, y) = x + y + producer_friend(x, y);
        consumer(x, y) = producer(x, y);

        producer.compute_root().async();
        consumer.compute_root();
        producer_friend.compute_at(producer, Var::outermost());

        Buffer<int> out = consumer.realize({256, 256});

        out.for_each_element([&](int x, int y) {
            int correct = 2 * (x + y);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n",
                       x, y, out(x, y), correct);
                exit(1);
            }
        });
    }

    // Two callers racing on a fresh, small thread pool. Each pipeline
    // reserves more threads than the pool can give both at once, so one
    // must start once the other returns its reservation.
    {
        Func f0, f1, f2, f3;
        Var x, y;
        f0(x, y) = x + y;
        f1(x, y) = f0(x, y) + 1;
        f2(x, y) = f1(x, y);
        f2(x, y) += f0(x, y);
        f3(x, y) = f2(x, y) + f1(x, y);

        f0.compute_root().async();
        f1.compute_root();
        f2.compute_root().async();
        f3.compile_jit();

        using shutdown_fn = void (*)();
        auto shutdown = (shutdown_fn)Internal::JITSharedRuntime::find_symbol(
            get_jit_target_from_environment(), "halide_shutdown_thread_pool");
        int old_threads = Internal::JITSharedRuntime::set_num_threads(2);
        for (int i = 0; i < 500; i++) {
            shutdown();
            std::vector<std::thread> callers;
            for (int c = 0; c < 2; c++) {
                callers.emplace_back([&]() {
                    Buffer<int> out = f3.realize({16, 16});
                    out.for_each_element([&](int x, int y) {
                        int correct = 3 * (x + y) + 2;
                        if (out(x, y) != correct) {
                            printf("out(%d, %d) = %d instead of %d\n",
                                   x, y, out(x, y), correct);
                            exit(1);
                        }
                    });
                });
            }
            for (auto &t : callers) {
                t.join();
            }
        }
        Internal::JITSharedRuntime::set_num_threads(old_threads);
    }

    // Regression test: folded async producer inside a GuardWithIf-partitioned
    // loop produces an epilogue loop whose no-op Acquire count depends on the
    // loop variable.
    {
        Var x("x"), y("y"), xo("xo"), xi("xi"), yo("yo"), yi("yi");
        Func f0("f0"), f1("f1"), f2("f2"), f3("f3"), f4("f4"), f5("f5");
        f0(x, y) = cast<uint32_t>(x) + cast<uint32_t>(y) + 5;
        f1(x, y) = cast<uint32_t>(3) + f0(x + 1, y);
        f2(x, y) = ((cast<uint32_t>(6) + f1(x - 1, y)) * 3 + f0(x, y - 1)) * 3 + f1(x + 1, y + 1);
        f3(x, y) = cast<uint32_t>(9) + f2(x, y + 1);
        f4(x, y) = cast<uint32_t>(12) + f3(x + 1, y + 1);
        f5(x, y) = cast<uint32_t>(15) + f4(x - 1, y);

        f5.split(y, yo, yi, 2).reorder(yi, yo, x);
        f4.compute_at(f5, yo).store_root().async().split(y, yo, yi, 3, TailStrategy::GuardWithIf).reorder(x, yi, yo).parallel(yo).parallel(x);
        f3.compute_at(f4, x).async().reorder(x, y);
        f2.compute_at(f3, x).store_at(f4, x).async().split(x, xo, xi, 4, TailStrategy::GuardWithIf).reorder(xi, xo, y).parallel(y).parallel(xi);
        f1.compute_at(f4, yi).store_at(f4, yo).async().reorder(x, y).parallel(x);
        f0.compute_root().async().split(x, xo, xi, 2).reorder(xi, xo, y).parallel(y);

        for (int h : {33, 34}) {
            Buffer<uint32_t> out = f5.realize({13, h});
            out.for_each_element([&](int x, int y) {
                uint32_t v_f1_m = 3 + (uint32_t)x + (uint32_t)(y + 2) + 5;
                uint32_t v_f0 = (uint32_t)x + (uint32_t)(y + 1) + 5;
                uint32_t v_f1_p = 3 + (uint32_t)(x + 2) + (uint32_t)(y + 3) + 5;
                uint32_t v_f2 = ((6 + v_f1_m) * 3 + v_f0) * 3 + v_f1_p;
                uint32_t correct = 15 + 12 + 9 + v_f2;
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %u instead of %u\n",
                           x, y, out(x, y), correct);
                    exit(1);
                }
            });
        }
    }

    printf("Success!\n");
    return 0;
}
