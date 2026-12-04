#include "startup_stubs/ordered_indirect_copy.h"

#include <cstdio>
#include <cstdlib>

static void check(bool predicate, const char* message)
{
    if (!predicate) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

int main()
{
    x2w_startup::OrderedIndirectCopy<unsigned, unsigned, unsigned, unsigned> copies;
    unsigned completed = 0;
    const auto reached = [&](unsigned fence) { return fence <= completed; };
    constexpr unsigned object = 1, producer = 1, consumer = 2, same = 3, other = 4;
    copies.record(producer, object, 0, 16, true);
    copies.record(producer, object, 16, 16, true);
    check(!copies.require(consumer, object, 4, 20), "another recording is not yet submitted");
    copies.submit(producer, same, 1, true);
    check(copies.require(consumer, object, 4, 20), "adjacent copies cover the confirmed range");
    check(copies.has_requirements_for(consumer, object), "the recorded indirect consumer protects its source buffer");
    check(!copies.has_requirements_for(consumer, object + 1), "the recorded indirect consumer permits a separate buffer repair");
    check(copies.cut(consumer) && copies.has_requirements_for(consumer, object), "a cut retains the prefix dependency");
    check(copies.valid_for_queue(consumer, same, reached), "same queue ordered before the consumer");
    check(!copies.valid_for_queue(consumer, other, reached), "another queue needs GPU completion");
    completed = 1;
    check(copies.valid_for_queue(consumer, other, reached), "producer fence opens the cross-queue range");

    copies.reset(producer);
    copies.record(producer, object, 24, 8, false);
    copies.submit(producer, other, 2, true);
    check(copies.valid_for_queue(consumer, same, reached), "a disjoint overwrite keeps the proof");
    check(!copies.require(5, object, 12, 20), "an unproven write cuts newer exact coverage");
    copies.reset(producer);
    copies.record(producer, object, 12, 1, true);
    copies.submit(producer, other, 3, true);
    check(!copies.valid_for_queue(consumer, same, reached), "an overlapping producer changes the generation");
    check(copies.require(6, object, 4, 20), "new consumer sees mixed generations");
    check(!copies.valid_for_queue(6, same, reached), "new producer's pending part cannot reuse a completed adjacent range");
    completed = 3;
    check(copies.valid_for_queue(6, same, reached), "each adjacent producer has completed");
    copies.invalidate(object, 24, 16);
    check(copies.valid_for_queue(6, same, reached), "a disjoint CPU upload preserved the producer proof");
    copies.invalidate(object, 12, 4);
    check(!copies.valid_for_queue(6, same, reached), "an overlapping CPU upload invalidated the producer proof");
    check(!copies.require(10, object, 12, 4), "a CPU upload did not create a GPU producer proof");
    check(copies.require(11, object, 16, 8), "CPU upload preserved untouched copied bytes");

    copies.reset(producer);
    copies.record(producer, object, 0, 24, true);
    copies.submit(producer, same, 0, false);
    check(!copies.valid_for_queue(6, same, reached), "an unfenced submit cannot carry the older proof");
    check(!copies.require(7, object, 4, 20), "an unfenced submit does not grant new proof");
    copies.record(producer, object, 0, 8, true);
    check(copies.require(producer, object, 0, 8), "an earlier local copy needs no cross-list proof");
    copies.record(producer, object, 4, 4, false);
    check(!copies.require(producer, object, 0, 8), "a local invalidating writer also cuts exact coverage");

    copies.reset(producer);
    copies.record(producer, object, 0, 24, true);
    copies.submit(producer, same, 4, true);
    check(copies.require(8, object, 4, 20), "valid before releasing the resource");
    copies.forget_resource(object);
    copies.submit(producer, same, 5, true);
    check(!copies.valid_for_queue(8, same, reached) && !copies.require(9, object, 4, 20),
          "a recycled identity cannot revive committed or recorded coverage");
    copies.reset(8);
    check(copies.valid_for_queue(8, same, reached), "reset drops a discarded recording's claims");

    constexpr unsigned chain = 20, prefix_user = 21, tail_user = 22;
    copies.record(chain, object, 0, 16, true);
    check(copies.cut(chain), "record a prefix at the memory boundary");
    check(copies.require(chain, object, 0, 16), "the continuation sees its earlier local copy");
    copies.record(chain, object, 16, 16, true);
    copies.submit(chain, same, 6, true, 0);
    check(copies.require(prefix_user, object, 0, 16), "the first fragment publishes its exact bytes");
    check(!copies.require(tail_user, object, 16, 16), "the prefix cannot publish the blocked continuation");
    copies.submit(chain, same, 9, true, 1);
    completed = 6;
    check(copies.valid_for_queue(prefix_user, other, reached), "another queue can use the prefix before the continuation runs");
    check(copies.require(tail_user, object, 16, 16), "the continuation gets a separate submission generation");
    check(!copies.valid_for_queue(tail_user, other, reached), "prefix completion is insufficient for the continuation");
    completed = 9;
    check(copies.valid_for_queue(tail_user, other, reached), "the continuation fence opens only its bytes");
    return 0;
}
