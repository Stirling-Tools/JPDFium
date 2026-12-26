package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.AnnotationBindings;
import stirling.software.jpdfium.panama.DocBindings;
import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.FormFillBindings;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Read form fields from widget annotations.
 *
 * <p>Requires a FORMHANDLE obtained via FPDFDOC_InitFormFillEnvironment.
 * Each widget annotation is inspected for field type, name, value, options, etc.
 */
public final class PdfFormReader {

    private static final int SCRATCH_BYTES = 1024;

    private PdfFormReader() {}

    /**
     * Read all form fields across all pages.
     *
     * @param rawDoc  raw FPDF_DOCUMENT
     * @param pages   list of rawPage MemorySegments, one per page
     * @return all form fields found
     */
    public static List<FormField> readAll(MemorySegment rawDoc, List<MemorySegment> pages) {
        try (var res = initFormResource(rawDoc)) {
            if (res.formHandle.equals(MemorySegment.NULL)) return Collections.emptyList();
            List<FormField> fields = new ArrayList<>();
            for (int p = 0; p < pages.size(); p++) {
                try (Arena arena = Arena.ofConfined()) {
                    MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
                    MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
                    fields.addAll(readPageInternal(res.formHandle, pages.get(p), p, scratch, rectSeg));
                }
            }
            return Collections.unmodifiableList(fields);
        }
    }

    /**
     * Read form fields from a single page.
     *
     * @param rawDoc  raw FPDF_DOCUMENT
     * @param rawPage raw FPDF_PAGE
     * @param pageIndex 0-based page index
     * @return form fields on this page
     */
    public static List<FormField> readPage(MemorySegment rawDoc, MemorySegment rawPage, int pageIndex) {
        try (var res = initFormResource(rawDoc); Arena arena = Arena.ofConfined()) {
            if (res.formHandle.equals(MemorySegment.NULL)) return Collections.emptyList();
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            return readPageInternal(res.formHandle, rawPage, pageIndex, scratch, rectSeg);
        }
    }

    private static List<FormField> readPageInternal(MemorySegment formHandle, MemorySegment rawPage,
                                                    int pageIndex, MemorySegment scratch,
                                                    MemorySegment rectSeg) {
        // FORM_OnAfterLoadPage is required for export values, IsChecked, and other
        // form-field metadata to become available on the annotations.
        try { FormFillBindings.FORM_OnAfterLoadPage.invokeExact(rawPage, formHandle); }
        catch (Throwable t) { NativeRuntime.rethrowFatal(t); }

        try {
            return readPageAnnotations(formHandle, rawPage, pageIndex, scratch, rectSeg);
        } finally {
            try { FormFillBindings.FORM_OnBeforeClosePage.invokeExact(rawPage, formHandle); }
            catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
    }

    private static List<FormField> readPageAnnotations(MemorySegment formHandle, MemorySegment rawPage,
                                                       int pageIndex, MemorySegment scratch,
                                                       MemorySegment rectSeg) {
        int annotCount;
        try {
            annotCount = (int) AnnotationBindings.FPDFPage_GetAnnotCount.invokeExact(rawPage);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        List<FormField> fields = new ArrayList<>();
        for (int i = 0; i < annotCount; i++) {
            MemorySegment annot;
            try {
                annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(rawPage, i);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            if (annot.equals(MemorySegment.NULL)) continue;

            try {
                int subtype;
                try {
                    subtype = (int) AnnotationBindings.FPDFAnnot_GetSubtype.invokeExact(annot);
                } catch (Throwable t) { throw new JPDFiumException(t); }
                if (subtype != 20) continue; // 20 = WIDGET

                int fieldTypeCode;
                try {
                    fieldTypeCode = (int) AnnotationBindings.FPDFAnnot_GetFormFieldType.invokeExact(formHandle, annot);
                } catch (Throwable t) { continue; }

                FormFieldType fieldType = FormFieldType.fromCode(fieldTypeCode);
                String name = getFormFieldString(AnnotationBindings.FPDFAnnot_GetFormFieldName, formHandle, annot, scratch);
                String value = getFormFieldString(AnnotationBindings.FPDFAnnot_GetFormFieldValue, formHandle, annot, scratch);
                String exportValue = getFormFieldString(AnnotationBindings.FPDFAnnot_GetFormFieldExportValue, formHandle, annot, scratch);
                String tooltip = getFormFieldString(AnnotationBindings.FPDFAnnot_GetFormFieldAlternateName, formHandle, annot, scratch);

                boolean checked = false;
                try {
                    checked = (int) AnnotationBindings.FPDFAnnot_IsChecked.invokeExact(formHandle, annot) != 0;
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }

                int flags = 0;
                try {
                    flags = (int) AnnotationBindings.FPDFAnnot_GetFormFieldFlags.invokeExact(formHandle, annot);
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
                boolean readOnly = (flags & 1) != 0;
                boolean required = (flags & 2) != 0;

                // Options
                int optCount = 0;
                try {
                    optCount = (int) AnnotationBindings.FPDFAnnot_GetOptionCount.invokeExact(formHandle, annot);
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }

                List<String> options = new ArrayList<>();
                List<Integer> selectedIndices = new ArrayList<>();
                for (int o = 0; o < optCount; o++) {
                    String label = getOptionLabel(formHandle, annot, o, scratch);
                    options.add(label);
                    try {
                        if ((int) AnnotationBindings.FPDFAnnot_IsOptionSelected.invokeExact(formHandle, annot, o) != 0) {
                            selectedIndices.add(o);
                        }
                    } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
                }

                Rect rect = getAnnotRect(annot, rectSeg);
                fields.add(new FormField(pageIndex, name, fieldType, value, exportValue,
                        checked, readOnly, required, tooltip, options, selectedIndices, rect));
            } finally {
                try { AnnotationBindings.FPDFPage_CloseAnnot.invokeExact(annot); }
                catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
        }
        return fields;
    }

    private static String getFormFieldString(MethodHandle mh,
                                              MemorySegment formHandle, MemorySegment annot,
                                              MemorySegment scratch) {
        try {
            long needed = (long) mh.invokeExact(formHandle, annot, MemorySegment.NULL, 0L);
            if (needed <= 2) return "";
            if (needed <= scratch.byteSize()) {
                return readFormFieldString(mh, formHandle, annot, scratch, needed);
            }
            try (Arena tmp = Arena.ofConfined()) {
                return readFormFieldString(mh, formHandle, annot, tmp.allocate(needed), needed);
            }
        } catch (Throwable t) { return ""; }
    }

    private static String readFormFieldString(MethodHandle mh, MemorySegment formHandle,
                                              MemorySegment annot, MemorySegment buf,
                                              long needed) throws Throwable {
        long written = (long) mh.invokeExact(formHandle, annot, buf, needed);
        return FfmHelper.fromWideString(buf, written);
    }

    private static String getOptionLabel(MemorySegment formHandle, MemorySegment annot, int index,
                                         MemorySegment scratch) {
        try {
            long needed = (long) AnnotationBindings.FPDFAnnot_GetOptionLabel.invokeExact(
                    formHandle, annot, index, MemorySegment.NULL, 0L);
            if (needed <= 2) return "";
            if (needed <= scratch.byteSize()) {
                return readOptionLabel(formHandle, annot, index, scratch, needed);
            }
            try (Arena tmp = Arena.ofConfined()) {
                return readOptionLabel(formHandle, annot, index, tmp.allocate(needed), needed);
            }
        } catch (Throwable t) { return ""; }
    }

    private static String readOptionLabel(MemorySegment formHandle, MemorySegment annot, int index,
                                          MemorySegment buf, long needed) throws Throwable {
        long written = (long) AnnotationBindings.FPDFAnnot_GetOptionLabel.invokeExact(
                formHandle, annot, index, buf, needed);
        return FfmHelper.fromWideString(buf, written);
    }

    private static Rect getAnnotRect(MemorySegment annot, MemorySegment rectSeg) {
        try {
            int ok = (int) AnnotationBindings.FPDFAnnot_GetRect.invokeExact(annot, rectSeg);
            if (ok == 0) return new Rect(0, 0, 0, 0);
            float left = rectSeg.get(ValueLayout.JAVA_FLOAT, 0);
            float top = rectSeg.get(ValueLayout.JAVA_FLOAT, 4);
            float right = rectSeg.get(ValueLayout.JAVA_FLOAT, 8);
            float bottom = rectSeg.get(ValueLayout.JAVA_FLOAT, 12);
            return new Rect(left, bottom, right - left, top - bottom);
        } catch (Throwable t) { return new Rect(0, 0, 0, 0); }
    }

    /**
     * Holds a FORMHANDLE together with the Arena that backs its FPDF_FORMFILLINFO struct.
     * The arena must stay open while PDFium holds a pointer to formInfo.
     */
    @SuppressWarnings("MustBeClosedChecker") // closed by closeFormResource
    private record FormResource(MemorySegment formHandle, Arena arena) implements AutoCloseable {
        @Override
        public void close() {
            try {
                DocBindings.FPDFDOC_ExitFormFillEnvironment.invokeExact(formHandle);
            } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            arena.close();
        }
    }

    @SuppressWarnings("MustBeClosedChecker") // arena ownership transfers to FormResource
    private static FormResource initFormResource(MemorySegment rawDoc) {
        Arena arena = Arena.ofConfined();
        try {
            MemorySegment formInfo = arena.allocate(168);
            formInfo.set(ValueLayout.JAVA_INT, 0, 1); // version = 1
            MemorySegment formHandle = (MemorySegment) DocBindings.FPDFDOC_InitFormFillEnvironment
                    .invokeExact(rawDoc, formInfo);
            return new FormResource(formHandle, arena);
        } catch (Throwable t) {
            arena.close();
            return new FormResource(MemorySegment.NULL, Arena.ofConfined());
        }
    }
}
