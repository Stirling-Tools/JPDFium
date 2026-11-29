/**
 * PII detection engines used by {@link PdfRedactor}.
 *
 * <p>These classes are normally configured through {@link RedactOptions} and
 * driven by the redactor: {@link PatternEngine} runs PCRE2 JIT pattern
 * matching, {@link GlyphRedactor} handles glyph-precise removal,
 * {@link XmpRedactor} cleans metadata, and {@link EntityRedactor} matches named
 * entities.
 *
 * @see PiiCategory
 */
package stirling.software.jpdfium.redact.pii;

import stirling.software.jpdfium.redact.PdfRedactor;
import stirling.software.jpdfium.redact.RedactOptions;
