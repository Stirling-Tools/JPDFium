package stirling.software.jpdfium.panama;

import stirling.software.jpdfium.exception.JPDFiumException;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.StructLayout;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.ArrayList;
import java.util.List;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;

/**
 * Bounded {@code FPDF_FILEWRITE} upcall sink used by the in-memory save fast
 * path. Chunks are copied into arena-owned native segments while PDFium
 * serializes, so the streaming threshold and any explicit output cap are
 * enforced during native serialization instead of after an unbounded buffer
 * has already been allocated.
 */
final class BoundedFileWriteSink {

    enum Overflow {
        NONE,
        STREAM_LIMIT,
        OUTPUT_CAP
    }

    record Result(Overflow overflow, List<MemorySegment> chunks, long length,
                  boolean ok, Throwable failure, int writeCalls) {}

    @FunctionalInterface
    interface ChunkAllocator {
        MemorySegment allocate(Arena arena, long size);
    }

    /** Matches FPDF_NO_INCREMENTAL in PDFium's fpdf_save.h. */
    private static final int FPDF_NO_INCREMENTAL = 2;

    // FPDF_FILEWRITE struct: { int version; void* WriteBlock; }
    private static final StructLayout FPDF_FILEWRITE_LAYOUT = MemoryLayout.structLayout(
            JAVA_INT.withName("version"),
            MemoryLayout.paddingLayout(4),
            ADDRESS.withName("WriteBlock"));

    private static final MemoryLayout C_LONG_LAYOUT =
            Linker.nativeLinker().canonicalLayouts().get("long");

    private static final FunctionDescriptor DESCRIPTOR =
            FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, C_LONG_LAYOUT);

    private static final MethodHandle CALLBACK = resolveCallback();

    private static final ThreadLocal<State> STATE = new ThreadLocal<>();

    private BoundedFileWriteSink() {}

    private static final class State {
        final Arena arena;
        final long streamLimit;
        final long outputCap;
        final ChunkAllocator allocator;
        final List<MemorySegment> chunks = new ArrayList<>();
        long total;
        int writeCalls;
        Overflow overflow = Overflow.NONE;
        Throwable failure;

        State(Arena arena, long streamLimit, long outputCap, ChunkAllocator allocator) {
            this.arena = arena;
            this.streamLimit = streamLimit;
            this.outputCap = outputCap;
            this.allocator = allocator;
        }
    }

    private static MethodHandle resolveCallback() {
        boolean longCarrier = C_LONG_LAYOUT.byteSize() != 4;
        MethodType type = longCarrier
                ? MethodType.methodType(int.class, MemorySegment.class, MemorySegment.class,
                        long.class)
                : MethodType.methodType(int.class, MemorySegment.class, MemorySegment.class,
                        int.class);
        String name = longCarrier ? "writeBlockCallback" : "writeBlockCallbackInt";
        try {
            return MethodHandles.lookup().findStatic(BoundedFileWriteSink.class, name, type);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    /**
     * Serialize {@code rawDoc} through {@code FPDF_SaveAsCopy}, copying chunks
     * into {@code arena} only while they fit within both budgets.
     */
    static Result save(MemorySegment rawDoc, long streamLimit, long outputCap, Arena arena) {
        return save(rawDoc, streamLimit, outputCap, arena, Arena::allocate);
    }

    static Result save(MemorySegment rawDoc, long streamLimit, long outputCap, Arena arena,
                       ChunkAllocator allocator) {
        State state = new State(arena, streamLimit, outputCap, allocator);
        STATE.set(state);
        try {
            MemorySegment stub = Linker.nativeLinker().upcallStub(CALLBACK, DESCRIPTOR, arena);
            MemorySegment fileWrite = arena.allocate(FPDF_FILEWRITE_LAYOUT);
            fileWrite.set(JAVA_INT, 0, 1);
            fileWrite.set(ADDRESS, FPDF_FILEWRITE_LAYOUT.byteOffset(
                    MemoryLayout.PathElement.groupElement("WriteBlock")), stub);
            int ok;
            try {
                ok = (int) DocBindings.FPDF_SaveAsCopy.invokeExact(
                        rawDoc, fileWrite, FPDF_NO_INCREMENTAL);
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new JPDFiumException("FPDF_SaveAsCopy failed", t);
            }
            boolean succeeded = ok != 0
                    && state.overflow == Overflow.NONE
                    && state.failure == null;
            return new Result(state.overflow, List.copyOf(state.chunks), state.total,
                    succeeded, state.failure, state.writeCalls);
        } finally {
            STATE.remove();
        }
    }

    @SuppressWarnings("unused")
    private static int writeBlockCallback(MemorySegment pThis, MemorySegment pData, long size) {
        return writeBlock(pThis, pData, size);
    }

    /** LLP64 (Windows) variant: C unsigned long is 32 bits there, so the carrier is int. */
    @SuppressWarnings("unused")
    private static int writeBlockCallbackInt(MemorySegment pThis, MemorySegment pData, int size) {
        return writeBlock(pThis, pData, Integer.toUnsignedLong(size));
    }

    private static int writeBlock(MemorySegment pThis, MemorySegment pData, long size) {
        State state = null;
        try {
            state = STATE.get();
            if (pThis == null || pThis.address() == 0 || state == null) {
                return 0;
            }
            if (state.failure != null || state.overflow != Overflow.NONE) {
                return 0;
            }
            if (size == 0) {
                return 1;
            }
            if (pData == null || size < 0) {
                return 0;
            }
            state.writeCalls++;
            long newTotal;
            try {
                newTotal = Math.addExact(state.total, size);
            } catch (ArithmeticException e) {
                state.overflow = Overflow.OUTPUT_CAP;
                return 0;
            }
            if (state.outputCap > 0 && newTotal > state.outputCap) {
                state.overflow = Overflow.OUTPUT_CAP;
                return 0;
            }
            if (state.streamLimit > 0 && newTotal > state.streamLimit) {
                state.overflow = Overflow.STREAM_LIMIT;
                return 0;
            }
            MemorySegment target = state.allocator.allocate(state.arena, size);
            MemorySegment.copy(pData.reinterpret(size), 0, target, 0, size);
            state.chunks.add(target);
            state.total = newTotal;
            return 1;
        } catch (Throwable t) {
            if (state != null) {
                state.failure = t;
            }
            return 0;
        }
    }
}
