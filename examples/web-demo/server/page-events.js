// Event mapping: reduce protobuf shapes to the compact JSON the page renders.
"use strict";

const { imageUri, withShowableImages } = require("../image-ref");

function shortLabel(label) {
  return typeof label === "string" ? label.replace("DOC_ITEM_LABEL_", "").toLowerCase() : "text";
}

// Boxes reach the page in whichever origin their producer measures in: the
// CV path's rasters are top-left pixels, a collector's fold of a PDF is
// bottom-left points. The page draws in top-left, so a bottom-left box is
// flipped against the page height here, once, and the JSON the page exports
// is top-left throughout.
function mapBoundingBox(bbox, pageHeight) {
  if (!bbox) return null;
  const l = Number(bbox.l) || 0;
  const r = Number(bbox.r) || 0;
  let t = Number(bbox.t) || 0;
  let b = Number(bbox.b) || 0;
  if (bbox.coordOrigin === "COORD_ORIGIN_BOTTOMLEFT" && pageHeight) {
    const top = pageHeight - Math.max(t, b);
    const bottom = pageHeight - Math.min(t, b);
    t = top;
    b = bottom;
  }
  return {
    l: Math.min(l, r),
    t: Math.min(t, b),
    r: Math.max(l, r),
    b: Math.max(t, b),
  };
}

function mapText(baseText, pageHeight) {
  const kind = baseText.item;
  if (!kind || !baseText[kind]) return null;
  // Every text variant wraps TextItemBase as `base` except CodeItem, which
  // inlines the same fields (see document.proto).
  const node = baseText[kind];
  const base = kind === "code" ? node : node.base;
  if (!base) return null;
  const prov = Array.isArray(base.prov) && base.prov.length > 0 ? base.prov[0] : null;
  return {
    ref: base.selfRef,
    label: shortLabel(base.label),
    text: base.text,
    bbox: prov ? mapBoundingBox(prov.bbox, pageHeight) : null,
  };
}

function mapTable(table, pageHeight) {
  const prov = Array.isArray(table.prov) && table.prov.length > 0 ? table.prov[0] : null;
  const data = table.data || {};
  return {
    ref: table.selfRef,
    bbox: prov ? mapBoundingBox(prov.bbox, pageHeight) : null,
    numRows: data.numRows || 0,
    numCols: data.numCols || 0,
    cells: (data.tableCells || []).map((cell) => ({
      text: cell.text,
      row: cell.startRowOffsetIdx,
      col: cell.startColOffsetIdx,
      rowSpan: cell.rowSpan,
      colSpan: cell.colSpan,
      header: Boolean(cell.columnHeader),
      bbox: mapBoundingBox(cell.bbox, pageHeight),
    })),
  };
}

function mapPicture(picture, pageHeight) {
  const prov = Array.isArray(picture.prov) && picture.prov.length > 0 ? picture.prov[0] : null;
  // The classifier's distribution rides an annotation (see document_assembly.cpp),
  // sorted most-confident first.
  const predictions = [];
  const barcodes = [];
  for (const annotation of picture.annotations || []) {
    if (annotation.classification) {
      for (const predicted of annotation.classification.predictedClasses || []) {
        predictions.push(predicted);
      }
    }
    // Decoded codes ride the typed barcode arm only.
    if (annotation.barcode) {
      barcodes.push({ format: annotation.barcode.format, value: annotation.barcode.value });
    }
  }
  return {
    ref: picture.selfRef,
    bbox: prov ? mapBoundingBox(prov.bbox, pageHeight) : null,
    classes: predictions.slice(0, 3).map((p) => ({ name: p.className, confidence: p.confidence })),
    barcodes,
    imageUri: imageUri(picture.image),
  };
}

function mapEvent(event) {
  if (event.page) {
    const page = event.page;
    const pageHeight = page.pageMeta && page.pageMeta.size ? Number(page.pageMeta.size.height) : 0;
    return {
      type: "page",
      pageNumber: page.pageNumber,
      totalPages: event.totalPages,
      size: page.pageMeta && page.pageMeta.size ? page.pageMeta.size : null,
      // Present when the server runs with GRPARSE_PAGE_IMAGES=on: a preview
      // of the page raster the boxes were measured on, as a data URI.
      image: imageUri(page.pageMeta && page.pageMeta.image),
      texts: (page.texts || []).map((text) => mapText(text, pageHeight)).filter(Boolean),
      offsets: (page.textOffsets || []).map((offset) => ({
        ref: offset.selfRef,
        start: offset.utfStart,
        end: offset.utfEnd,
        source: offset.source === "TEXT_SOURCE_DIGITAL_PDF" ? "digital"
          : offset.source === "TEXT_SOURCE_OCR" ? "ocr"
          : null,
        confidence: offset.confidence,
      })),
      tables: (page.tables || []).map((table) => mapTable(table, pageHeight)),
      pictures: (page.pictures || []).map((picture) => mapPicture(picture, pageHeight)),
    };
  }
  if (event.complete) {
    return {
      type: "complete",
      totalPages: event.totalPages,
      collectorFailures: (event.complete.collectorFailures || []).map((failure) => ({
        collector: failure.collector,
        error: failure.error,
      })),
    };
  }
  if (event.collectorDocument) {
    const doc = event.collectorDocument.document || {};
    return {
      type: "collector",
      collector: event.collectorDocument.collector,
      texts: (doc.texts || []).length,
      tables: (doc.tables || []).length,
      pictures: (doc.pictures || []).length,
      warnings: event.collectorDocument.warnings || [],
      // The collector's complete projected Document rides along so the page
      // can show page-less formats (epub, email, ...) as content instead of
      // an empty page rail: the union the collectors produced is the result.
      document: withShowableImages(doc),
    };
  }
  return { type: "other" };
}

module.exports = { mapText, mapEvent };
