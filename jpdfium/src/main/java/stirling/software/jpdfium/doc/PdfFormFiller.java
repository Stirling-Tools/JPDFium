package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.FormFillException;
import stirling.software.jpdfium.model.BooleanString;
import stirling.software.jpdfium.panama.AnnotationBindings;
import stirling.software.jpdfium.panama.DocBindings;
import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.FormFillBindings;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageEditBindings;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;

/**
 * Programmatic form filling for PDF AcroForms. Supports text fields, checkboxes,
 * radio buttons, combo boxes, and list boxes.
 *
 * <p>The filler collects all desired field values via builder methods and applies them
 * atomically in {@link #apply()}, which manages the complete PDFium form-fill lifecycle
 * (environment init -> page notifications -> value writes -> focus commit -> cleanup).
 *
 * <h2>Quick start</h2>
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("form.pdf"))) {
 *     FillResult result = PdfFormFiller.fill(doc)
 *         .text("firstName", "Jane")
 *         .text("lastName",  "Doe")
 *         .check("agreeToTerms")
 *         .radio("filingStatus", "married")
 *         .select("state", "Illinois")
 *         .apply();
 *
 *     System.out.println(result.summary());
 *     doc.save(Path.of("filled.pdf"));
 * }
 * }</pre>
 *
 * <h2>Fill from a map</h2>
 * <pre>{@code
 * PdfFormFiller.fill(doc)
 *     .fromMap(Map.of("name", "Jane Doe", "agree", "Yes", "state", "IL"))
 *     .applyAndSave(Path.of("filled.pdf"));
 * }</pre>
 */
public final class PdfFormFiller {

    /** FPDFPage_Flatten() return values (fpdf_flatten.h). */
    private static final int FLATTEN_FAIL = 0;
    private static final int FLATTEN_SUCCESS = 1;

    private final PdfDocument document;

    // Type-specific fill operations (collected from builder calls)
    private final Map<String, String> textValues = new LinkedHashMap<>();
    private final Map<String, Boolean> checkboxValues = new LinkedHashMap<>();
    private final Map<String, String> radioValues = new LinkedHashMap<>();
    private final Map<String, List<String>> listLabelValues = new LinkedHashMap<>();
    private final Map<String, List<Integer>> listIndexValues = new LinkedHashMap<>();

    // Smart-map fill: type is detected at apply() time
    private final Map<String, String> mapValues = new LinkedHashMap<>();

    private boolean flattenAfterFill;

    private PdfFormFiller(PdfDocument document) {
        this.document = document;
    }

    /** Create a new filler for the given document. */
    public static PdfFormFiller fill(PdfDocument document) {
        return new PdfFormFiller(document);
    }

    // Text fields

    /**
     * Set a text field value. Also works for editable combo boxes.
     *
     * @param fieldName fully qualified field name as reported by {@code PdfFormReader}
     * @param value     the text to set
     */
    public PdfFormFiller text(String fieldName, String value) {
        textValues.put(fieldName, value);
        return this;
    }

    /** Set multiple text fields at once. */
    public PdfFormFiller text(Map<String, String> fields) {
        textValues.putAll(fields);
        return this;
    }

    // Checkboxes

    /** Check a checkbox (set to its "on" export value). */
    public PdfFormFiller check(String fieldName) {
        checkboxValues.put(fieldName, true);
        return this;
    }

    /** Uncheck a checkbox. */
    public PdfFormFiller uncheck(String fieldName) {
        checkboxValues.put(fieldName, false);
        return this;
    }

    /** Set checkbox to a specific state. */
    public PdfFormFiller checkbox(String fieldName, boolean checked) {
        checkboxValues.put(fieldName, checked);
        return this;
    }

    // Radio buttons

    /**
     * Select a radio button by the export value of the option to activate.
     * For example, {@code radio("gender", "male")} selects the radio button
     * whose export value is {@code "male"}.
     */
    public PdfFormFiller radio(String fieldName, String exportValue) {
        radioValues.put(fieldName, exportValue);
        return this;
    }

    // Combo and list boxes

    /**
     * Select a combo box or list box option by its visible label.
     */
    public PdfFormFiller select(String fieldName, String optionLabel) {
        listLabelValues.put(fieldName, List.of(optionLabel));
        return this;
    }

    /**
     * Select a combo box or list box option by its zero-based index.
     */
    public PdfFormFiller selectByIndex(String fieldName, int index) {
        listIndexValues.put(fieldName, List.of(index));
        return this;
    }

    /**
     * Select multiple options in a multi-select list box by label.
     */
    public PdfFormFiller selectMultiple(String fieldName, List<String> optionLabels) {
        listLabelValues.put(fieldName, List.copyOf(optionLabels));
        return this;
    }

    /**
     * Select multiple options in a multi-select list box by zero-based index.
     */
    public PdfFormFiller selectByIndices(String fieldName, List<Integer> indices) {
        listIndexValues.put(fieldName, List.copyOf(indices));
        return this;
    }

    // Smart fill from map

    /**
     * Smart-fill from a flat string map. The field type is detected at {@link #apply()} time:
     * <ul>
     *   <li>Text / editable combo: value is written directly.</li>
     *   <li>Checkbox: {@code "yes"/"true"/"1"/"on"} (case-insensitive) -> checked, else unchecked.</li>
     *   <li>Radio: value is matched against export values.</li>
     *   <li>Combo / list: value is matched against option labels (first match wins).</li>
     * </ul>
     *
     * <p>Explicit calls ({@link #text}, {@link #check}, {@link #radio}, etc.) take precedence
     * over map values when both target the same field.
     */
    public PdfFormFiller fromMap(Map<String, String> data) {
        mapValues.putAll(data);
        return this;
    }

    // Options

    /**
     * Flatten all modified pages after filling (bake field values into page content).
     * Makes those pages non-editable. Default: false.
     */
    public PdfFormFiller flatten() {
        this.flattenAfterFill = true;
        return this;
    }

    // Apply

    /**
     * Apply all accumulated fill operations to the document.
     *
     * <p>The document is modified in place. Call {@link PdfDocument#save(Path)} afterwards
     * to persist the changes.
     *
     * @return a {@link FillResult} describing which fields were filled and which were skipped
     * @throws FormFillException if the PDFium form environment cannot be initialised
     */
    public FillResult apply() {
        MemorySegment rawDoc = document.rawHandle();
        int pageCount = document.pageCount();

        List<String> filledList = new ArrayList<>();
        List<String> skippedList = new ArrayList<>();
        Set<Integer> pagesToFlatten = new LinkedHashSet<>();

        FormEnv formEnv = initFormEnvironment(rawDoc);
        try {  // NOPMD - form environment needs ordered native teardown
            Map<String, List<RadioMember>> radioGroupMembers = new LinkedHashMap<>();

            processStandardFields(formEnv, pageCount, filledList, pagesToFlatten, radioGroupMembers);
            processRadioGroups(formEnv.formHandle, radioGroupMembers, filledList, pagesToFlatten);
            collectSkipped(filledList, skippedList);

        } finally {
            safeSilent0(DocBindings.FPDFDOC_ExitFormFillEnvironment, formEnv.formHandle);
            formEnv.arena().close();
        }

        int flattenedPages = flattenTouchedPages(pagesToFlatten);
        if (!filledList.isEmpty()) {
            document.markContentModified();
        }
        return new FillResult(List.copyOf(filledList), List.copyOf(skippedList), flattenedPages);
    }

    // The arena is closed by the FormEnv owner (see closeFormEnvironment).
    @SuppressWarnings("MustBeClosedChecker")
    record FormEnv(MemorySegment formHandle, Arena arena) {}

    @SuppressWarnings("MustBeClosedChecker") // arena ownership transfers to FormEnv
    static FormEnv initFormEnvironment(MemorySegment rawDoc) {
        Arena formArena = Arena.ofConfined();
        MemorySegment formInfo = formArena.allocate(256);
        formInfo.set(ValueLayout.JAVA_INT, 0, 1);
        MemorySegment formHandle;
        try {
            formHandle = (MemorySegment) DocBindings.FPDFDOC_InitFormFillEnvironment
                    .invokeExact(rawDoc, formInfo);
        } catch (Throwable t) {
            formArena.close();
            throw new FormFillException("Failed to initialise form fill environment", t);
        }
        if (MemorySegment.NULL.equals(formHandle)) {
            formArena.close();
            throw new FormFillException("FPDFDOC_InitFormFillEnvironment returned NULL - document may have no form");
        }
        return new FormEnv(formHandle, formArena);
    }

    private void processStandardFields(FormEnv formEnv, int pageCount,
                                        List<String> filledList,
                                        Set<Integer> pagesToFlatten,
                                        Map<String, List<RadioMember>> radioGroupMembers) {
        for (int pageIdx = 0; pageIdx < pageCount; pageIdx++) {
            boolean[] pageModified = {false};
            PdfPage pdfPage = document.page(pageIdx);
            try (pdfPage) {
                MemorySegment rawPage = pdfPage.rawHandle();
                safeVoid(FormFillBindings.FORM_OnAfterLoadPage, rawPage, formEnv.formHandle);

                int annotCount = safeInt0(AnnotationBindings.FPDFPage_GetAnnotCount, rawPage);
                for (int annotIdx = 0; annotIdx < annotCount; annotIdx++) {
                    MemorySegment annot = safeSegment(AnnotationBindings.FPDFPage_GetAnnot, rawPage, annotIdx);
                    if (MemorySegment.NULL.equals(annot)) continue;
                    try {
                        processAnnotation(formEnv.formHandle, rawPage, annot, annotIdx, pageIdx,
                                filledList, pageModified, radioGroupMembers);
                    } finally {
                        safeSilent0(AnnotationBindings.FPDFPage_CloseAnnot, annot);
                    }
                }

                if (pageModified[0]) {
                    safeSilent0(FormFillBindings.FORM_ForceToKillFocus, formEnv.formHandle);
                }
                if (flattenAfterFill && pageModified[0]) {
                    pagesToFlatten.add(pageIdx);
                }
                safeVoid(FormFillBindings.FORM_OnBeforeClosePage, rawPage, formEnv.formHandle);

            } catch (FormFillException ffe) {
                throw ffe;
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new FormFillException("Error filling page " + pageIdx, t);
            }
        }
    }

    private void processRadioGroups(MemorySegment formHandle, Map<String, List<RadioMember>> radioGroupMembers,
                                     List<String> filledList, Set<Integer> pagesToFlatten) {
        for (Map.Entry<String, List<RadioMember>> entry : radioGroupMembers.entrySet()) {
            String fieldName = entry.getKey();
            String selectedExportValue = getRadioValue(fieldName);
            boolean filled = fillRadioGroup(formHandle, selectedExportValue, entry.getValue(), pagesToFlatten);
            if (filled && !filledList.contains(fieldName)) filledList.add(fieldName);
        }
    }

    /**
     * Apply all operations and immediately save to the given path.
     */
    public FillResult applyAndSave(Path output) {
        FillResult result = apply();
        document.save(output);
        return result;
    }

    // Annotation processing

    private void processAnnotation(MemorySegment formHandle, MemorySegment rawPage,
                                    MemorySegment annot, int annotIdx, int pageIdx,
                                    List<String> filledList, boolean[] pageModified,
                                    Map<String, List<RadioMember>> radioGroupMembers) throws Throwable {
        int subtype = safeInt0(AnnotationBindings.FPDFAnnot_GetSubtype, annot);
        if (subtype != 20) return; // 20 = FPDF_ANNOT_WIDGET

        int flags = safeInt0b(AnnotationBindings.FPDFAnnot_GetFormFieldFlags, formHandle, annot);
        if ((flags & 1) != 0) return; // read-only

        String fieldName = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldName, formHandle, annot);
        int typeCode = safeInt0b(AnnotationBindings.FPDFAnnot_GetFormFieldType, formHandle, annot);
        FormFieldType ft = FormFieldType.fromCode(typeCode);

        boolean filled = switch (ft) {
            case TEXT -> handleTextField(formHandle, rawPage, annot, fieldName);
            case CHECKBOX -> handleCheckbox(formHandle, rawPage, annot, fieldName);
            case RADIO -> {
                if (hasRadioOp(fieldName)) {
                    String exportVal = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldExportValue, formHandle, annot);
                    radioGroupMembers.computeIfAbsent(fieldName, k -> new ArrayList<>())
                            .add(new RadioMember(pageIdx, annotIdx, exportVal));
                }
                yield false; // handled in phase 2
            }
            case COMBOBOX -> handleCombo(formHandle, rawPage, annot, fieldName, flags);
            case LISTBOX -> handleList(formHandle, rawPage, annot, fieldName);
            default -> false;
        };

        if (filled) {
            if (!filledList.contains(fieldName)) filledList.add(fieldName);
            pageModified[0] = true;
        }
    }

    // Field handlers

    /**
     * Fill a text field using the focus -> select-all -> replace approach.
     * This updates both /V and the appearance stream.
     */
    private boolean handleTextField(MemorySegment formHandle, MemorySegment rawPage,
                                     MemorySegment annot, String fieldName) {
        String value = resolveTextValue(fieldName);
        if (value == null) return false;
        try (Arena arena = Arena.ofConfined()) {
            // Focus the annotation
            int focused = safeInt0b(FormFillBindings.FORM_SetFocusedAnnot, formHandle, annot);
            if (focused == 0) {
                setAnnotString(arena, annot, AnnotationKeys.V, value);
                return true;
            }
            // Select all existing text
            safeSilent0b(FormFillBindings.FORM_SelectAllText, formHandle, rawPage);
            // Replace with new text (updates /V + appearance stream)
            MemorySegment wideText = FfmHelper.toWideString(arena, value);
            FormFillBindings.FORM_ReplaceSelection.invokeExact(formHandle, rawPage, wideText);
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Toggle a checkbox using a simulated mouse click, with a fallback to
     * directly setting /V and /AS via SetStringValue if the click doesn't take effect.
     */
    private boolean handleCheckbox(MemorySegment formHandle, MemorySegment rawPage,
                                    MemorySegment annot, String fieldName) {
        Optional<Boolean> wanted = resolveCheckboxValue(fieldName);
        if (wanted.isEmpty()) return false;
        boolean wantChecked = wanted.get();
        try {
            // Read the export value for this checkbox (the "on" value)
            String exportValue = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldExportValue, formHandle, annot);
            if (exportValue.isEmpty()) exportValue = "Yes"; // common default

            // Read current value
            String currentValue = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldValue, formHandle, annot);
            boolean currentlyChecked = !currentValue.isEmpty()
                    && !"Off".equalsIgnoreCase(currentValue);
            if (currentlyChecked == wantChecked) return true; // already correct

            // Attempt 1: simulated mouse click at annotation centre
            double[] centre = getAnnotCentre(annot);
            if (centre != null) {
                FormFillBindings.FORM_OnLButtonDown.invokeExact(formHandle, rawPage, 0, centre[0], centre[1]);
                FormFillBindings.FORM_OnLButtonUp.invokeExact(formHandle, rawPage, 0, centre[0], centre[1]);

                // Verify click took effect
                String afterValue = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldValue, formHandle, annot);
                boolean nowChecked = !afterValue.isEmpty()
                        && !"Off".equalsIgnoreCase(afterValue);
                if (nowChecked == wantChecked) return true;
            }

            // Attempt 2: fallback - directly set /V and /AS string values
            try (Arena arena = Arena.ofConfined()) {
                String targetValue = wantChecked ? exportValue : "Off";
                setAnnotString(arena, annot, AnnotationKeys.V, targetValue);
                setAnnotString(arena, annot, AnnotationKeys.AS, targetValue);
                return true;
            }
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    private boolean handleCombo(MemorySegment formHandle, MemorySegment rawPage, MemorySegment annot,
                                 String fieldName, int flags) {
        boolean isEditable = (flags & (1 << 18)) != 0; // EDIT flag
        if (isEditable) {
            String value = resolveTextValue(fieldName);
            //noinspection VariableNotUsedInsideIf
            if (value != null) {
                return handleTextField(formHandle, rawPage, annot, fieldName);
            }
        }
        return handleList(formHandle, rawPage, annot, fieldName);
    }

    private boolean handleList(MemorySegment formHandle, MemorySegment rawPage,
                                MemorySegment annot, String fieldName) {
        List<Integer> indices = resolveListIndices(formHandle, annot, fieldName);
        if (indices == null || indices.isEmpty()) return false;

        // FORM_SetIndexSelected operates on the FOCUSED annotation - focus it first
        safeInt0b(FormFillBindings.FORM_SetFocusedAnnot, formHandle, annot);

        int optCount = safeInt0b(AnnotationBindings.FPDFAnnot_GetOptionCount, formHandle, annot);
        // Deselect all existing selections
        for (int i = 0; i < optCount; i++) {
            safeSilentInt4(FormFillBindings.FORM_SetIndexSelected, formHandle, rawPage, i, 0);
        }
        // Select desired indices and collect labels for /V fallback
        boolean any = false;
        List<String> selectedLabels = new ArrayList<>();
        for (int idx : indices) {
            if (idx >= 0 && idx < optCount) {
                int ok = safeInt4(FormFillBindings.FORM_SetIndexSelected, formHandle, rawPage, idx, 1);
                if (ok != 0) {
                    any = true;
                    String label = readOptionLabel(formHandle, annot, idx);
                    if (!label.isEmpty()) selectedLabels.add(label);
                }
            }
        }
        // Fallback: explicitly set /V for the first selected label so value readback works
        if (any && !selectedLabels.isEmpty()) {
            try (Arena arena = Arena.ofConfined()) {
                setAnnotString(arena, annot, AnnotationKeys.V, selectedLabels.getFirst());
            }
        }
        return any;
    }

    private boolean fillRadioGroup(MemorySegment formHandle, String selectedExportValue,
                                    List<RadioMember> members, Set<Integer> pagesToFlatten) {
        Map<Integer, List<RadioMember>> byPage = new LinkedHashMap<>();
        for (RadioMember m : members) {
            byPage.computeIfAbsent(m.pageIdx(), k -> new ArrayList<>()).add(m);
        }

        boolean anyFilled = false;
        for (Map.Entry<Integer, List<RadioMember>> entry : byPage.entrySet()) {
            int pageIdx = entry.getKey();
            PdfPage pdfPage = document.page(pageIdx);
            try (pdfPage) {
                MemorySegment rawPage = pdfPage.rawHandle();
                boolean pageModified = false;
                safeVoid(FormFillBindings.FORM_OnAfterLoadPage, rawPage, formHandle);
                for (RadioMember member : entry.getValue()) {
                    MemorySegment annot = safeSegment(AnnotationBindings.FPDFPage_GetAnnot, rawPage, member.annotIdx());
                    if (MemorySegment.NULL.equals(annot)) continue;
                    try {
                        boolean isTarget = selectedExportValue.equals(member.exportValue());

                        // Attempt 1: click the target radio button
                        if (isTarget) {
                            double[] centre = getAnnotCentre(annot);
                            if (centre != null) {
                                FormFillBindings.FORM_OnLButtonDown.invokeExact(formHandle, rawPage, 0, centre[0], centre[1]);
                                FormFillBindings.FORM_OnLButtonUp.invokeExact(formHandle, rawPage, 0, centre[0], centre[1]);
                            }

                            // Verify click took effect
                            String afterValue = readWideString(AnnotationBindings.FPDFAnnot_GetFormFieldValue, formHandle, annot);
                            if (selectedExportValue.equals(afterValue)) {
                                anyFilled = true;
                                pageModified = true;
                                continue;
                            }

                            // Attempt 2: fallback - set /V and /AS directly
                            try (Arena arena = Arena.ofConfined()) {
                                setAnnotString(arena, annot, AnnotationKeys.V, selectedExportValue);
                                setAnnotString(arena, annot, AnnotationKeys.AS, selectedExportValue);
                            }
                            anyFilled = true;
                            pageModified = true;
                        } else {
                            // Deselect non-target radio buttons via /AS = Off
                            try (Arena arena = Arena.ofConfined()) {
                                setAnnotString(arena, annot, AnnotationKeys.AS, "Off");
                            }
                        }
                    } catch (Throwable t) { NativeRuntime.rethrowFatal(t); } finally {
                        safeSilent0(AnnotationBindings.FPDFPage_CloseAnnot, annot);
                    }
                }
                if (pageModified) safeSilent0(FormFillBindings.FORM_ForceToKillFocus, formHandle);
                if (flattenAfterFill && pageModified) {
                    pagesToFlatten.add(pageIdx);
                }
                safeVoid(FormFillBindings.FORM_OnBeforeClosePage, rawPage, formHandle);
            } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
        return anyFilled;
    }

    // Value resolution

    private String resolveTextValue(String fieldName) {
        if (textValues.containsKey(fieldName)) return textValues.get(fieldName);
        if (mapValues.containsKey(fieldName)) return mapValues.get(fieldName);
        return null;
    }

    private Optional<Boolean> resolveCheckboxValue(String fieldName) {
        if (checkboxValues.containsKey(fieldName)) {
            return Optional.of(checkboxValues.get(fieldName));
        }
        if (mapValues.containsKey(fieldName)) {
            return Optional.of(BooleanString.parse(mapValues.get(fieldName)));
        }
        return Optional.empty();
    }

    private boolean hasRadioOp(String fieldName) {
        return radioValues.containsKey(fieldName) || mapValues.containsKey(fieldName);
    }

    private String getRadioValue(String fieldName) {
        if (radioValues.containsKey(fieldName)) return radioValues.get(fieldName);
        return mapValues.getOrDefault(fieldName, "");
    }

    private List<Integer> resolveListIndices(MemorySegment formHandle, MemorySegment annot, String fieldName) {
        if (listIndexValues.containsKey(fieldName)) return listIndexValues.get(fieldName);

        List<String> labels = listLabelValues.containsKey(fieldName)
                ? listLabelValues.get(fieldName)
                : mapValues.containsKey(fieldName) ? List.of(mapValues.get(fieldName)) : null;
        if (labels == null) return null;

        int optCount = safeInt0b(AnnotationBindings.FPDFAnnot_GetOptionCount, formHandle, annot);
        List<Integer> indices = new ArrayList<>();
        for (String label : labels) {
            for (int i = 0; i < optCount; i++) {
                if (label.equalsIgnoreCase(readOptionLabel(formHandle, annot, i))) {
                    indices.add(i);
                    break;
                }
            }
        }
        return indices;
    }

    private void collectSkipped(List<String> filled, List<String> skipped) {
        Set<String> all = new LinkedHashSet<>();
        all.addAll(textValues.keySet());
        all.addAll(checkboxValues.keySet());
        all.addAll(radioValues.keySet());
        all.addAll(listLabelValues.keySet());
        all.addAll(listIndexValues.keySet());
        all.addAll(mapValues.keySet());
        for (String name : all) {
            if (!filled.contains(name)) skipped.add(name);
        }
    }

    // Low-level helpers

    /**
     * Return the page-coordinate centre of an annotation's bounding rectangle,
     * or {@code null} if the rect cannot be read.
     * <p>The returned array is {@code [cx, cy]} in PDF page coordinates (origin bottom-left).
     * FS_RECTF layout: left, top, right, bottom (all floats).
     */
    private static double[] getAnnotCentre(MemorySegment annot) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment rect = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            int ok = (int) AnnotationBindings.FPDFAnnot_GetRect.invokeExact(annot, rect);
            if (ok == 0) return null;
            float left   = rect.get(ValueLayout.JAVA_FLOAT, 0);
            float top    = rect.get(ValueLayout.JAVA_FLOAT, 4);
            float right  = rect.get(ValueLayout.JAVA_FLOAT, 8);
            float bottom = rect.get(ValueLayout.JAVA_FLOAT, 12);
            return new double[]{(left + right) / 2.0, (top + bottom) / 2.0};
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return null;
        }
    }

    static String readWideString(MethodHandle mh, MemorySegment arg1, MemorySegment arg2) {
        try (Arena arena = Arena.ofConfined()) {
            long needed = (long) mh.invokeExact(arg1, arg2, MemorySegment.NULL, 0L);
            if (needed <= 2) return "";
            MemorySegment buf = arena.allocate(needed);
            long written = (long) mh.invokeExact(arg1, arg2, buf, needed);
            if (written <= 2) return "";
            return FfmHelper.fromWideString(buf, written);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return "";
        }
    }

    private static String readOptionLabel(MemorySegment formHandle, MemorySegment annot, int index) {
        try (Arena arena = Arena.ofConfined()) {
            long needed = (long) AnnotationBindings.FPDFAnnot_GetOptionLabel
                    .invokeExact(formHandle, annot, index, MemorySegment.NULL, 0L);
            if (needed <= 2) return "";
            MemorySegment buf = arena.allocate(needed);
            long written = (long) AnnotationBindings.FPDFAnnot_GetOptionLabel.invokeExact(formHandle, annot, index, buf, needed);
            if (written <= 2) return "";
            return FfmHelper.fromWideString(buf, written);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return "";
        }
    }

    /** Keeps the exact int return type that invokeExact requires. */
    private static void consume(int value) {
        if (value == Integer.MIN_VALUE) {
            throw new IllegalStateException("unexpected native return value");
        }
    }

    static void setAnnotString(Arena arena, MemorySegment annot, String key, String value) {
        try {
            byte[] keyBytes = key.getBytes(StandardCharsets.UTF_8);
            MemorySegment keyBuf = arena.allocate(keyBytes.length + 1L);
            MemorySegment.copy(keyBytes, 0, keyBuf, ValueLayout.JAVA_BYTE, 0, keyBytes.length);
            keyBuf.set(ValueLayout.JAVA_BYTE, keyBytes.length, (byte) 0);
            MemorySegment valueSeg = FfmHelper.toWideString(arena, value);
            // A rejected key leaves the field as it was; apply() must still finish.
            consume((int) AnnotationBindings.FPDFAnnot_SetStringValue.invokeExact(annot, keyBuf, valueSeg));
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
        }
    }

    // Typed invokers

    /** Invoke void(ADDRESS, ADDRESS) - throws FormFillException on error. */
    private static void safeVoid(MethodHandle mh, MemorySegment a, MemorySegment b) {
        try { mh.invokeExact(a, b); }
        catch (Throwable t) { throw new FormFillException("FFM call failed", t); }
    }

    /** Invoke void(ADDRESS) silently. */
    private static void safeSilent0(MethodHandle mh, MemorySegment a) {
        try { mh.invokeExact(a); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
        }
    }

    /** Invoke void(ADDRESS, ADDRESS) silently. */
    private static void safeSilent0b(MethodHandle mh, MemorySegment a, MemorySegment b) {
        try { mh.invokeExact(a, b); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
        }
    }

    /** Invoke int(ADDRESS) -> 0 on error. */
    private static int safeInt0(MethodHandle mh, MemorySegment a) {
        try { return (int) mh.invokeExact(a); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0;
        }
    }

    /** Invoke int(ADDRESS, ADDRESS) -> 0 on error. */
    private static int safeInt0b(MethodHandle mh, MemorySegment a, MemorySegment b) {
        try { return (int) mh.invokeExact(a, b); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0;
        }
    }

    /** Invoke long(ADDRESS, int, ADDRESS, long) -> 0 on error. */
    private static long safeLong4(MethodHandle mh, MemorySegment a, int b, MemorySegment c, long d) {
        if (mh == null) return 0L;
        try { return (long) mh.invokeExact(a, b, c, d); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0L;
        }
    }

    /** Invoke int(ADDRESS, int) -> 0 on error (e.g. FPDFPage_Flatten). */
    private static int safeInt2(MethodHandle mh, MemorySegment a, int b) {
        try { return (int) mh.invokeExact(a, b); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0;
        }
    }

    /**
     * Flatten the touched pages after the form fill environment has been torn
     * down: PDFium's FPDFPage_Flatten silently fails while a form environment
     * is active, which previously left every widget annotation in place.
     *
     * @return the number of pages flattened
     */
    private int flattenTouchedPages(Set<Integer> pageIndices) {
        if (!flattenAfterFill || pageIndices.isEmpty()) return 0;
        int flattened = 0;
        for (int pageIdx : pageIndices) {
            try (PdfPage page = document.page(pageIdx)) {
                if (!widgetsHaveAppearance(page.rawHandle())) {
                    // Flattening removes widget annotations; without an
                    // appearance stream the painted value would be lost, so
                    // leave this page unflattened.
                    continue;
                }
                int rc = safeInt2(PageEditBindings.FPDFPage_Flatten, page.rawHandle(), 0);
                if (rc == FLATTEN_SUCCESS) {
                    flattened++;
                } else if (rc == FLATTEN_FAIL) {
                    throw new FormFillException("FPDFPage_Flatten failed on page " + pageIdx);
                }
            }
        }
        return flattened;
    }

    /** True when every widget annotation on the page has a normal appearance. */
    private static boolean widgetsHaveAppearance(MemorySegment rawPage) {
        if (AnnotationBindings.FPDFAnnot_GetAP == null) {
            throw new IllegalStateException(
                    "FPDFAnnot_GetAP is unavailable in the loaded PDFium; cannot verify widget "
                            + "appearances before flattening");
        }
        int annotCount = safeInt0(AnnotationBindings.FPDFPage_GetAnnotCount, rawPage);
        for (int i = 0; i < annotCount; i++) {
            MemorySegment annot = safeSegment(AnnotationBindings.FPDFPage_GetAnnot, rawPage, i);
            if (MemorySegment.NULL.equals(annot)) continue;
            try {
                if (safeInt0(AnnotationBindings.FPDFAnnot_GetSubtype, annot) != 20) continue;
                long apLen = safeLong4(AnnotationBindings.FPDFAnnot_GetAP, annot, 0,
                        MemorySegment.NULL, 0L);
                // FPDFAnnot_GetAP returns the UTF-16LE length including the NUL
                // terminator, so a widget with no normal appearance yields 2.
                if (apLen <= 2) return false;
            } finally {
                safeSilent0(AnnotationBindings.FPDFPage_CloseAnnot, annot);
            }
        }
        return true;
    }

    /** Invoke int(ADDRESS, ADDRESS, int, int) -> 0 on error. */
    private static int safeInt4(MethodHandle mh, MemorySegment a, MemorySegment b, int c, int d) {
        try { return (int) mh.invokeExact(a, b, c, d); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0;
        }
    }

    /** Invoke void(ADDRESS, ADDRESS, int, int) silently. */
    private static void safeSilentInt4(MethodHandle mh, MemorySegment a, MemorySegment b, int c, int d) {
        try { mh.invokeExact(a, b, c, d); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
        }
    }

    /** Invoke ADDRESS(ADDRESS, int) -> NULL on error. */
    private static MemorySegment safeSegment(MethodHandle mh, MemorySegment a, int b) {
        try { return (MemorySegment) mh.invokeExact(a, b); } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return MemorySegment.NULL;
        }
    }

    // Internal records

    /** Identifies a radio button annotation by page + annotation index + export value. */
    private record RadioMember(int pageIdx, int annotIdx, String exportValue) {}
}
