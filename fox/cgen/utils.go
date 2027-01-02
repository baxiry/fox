package cgen

import (
	"fmt"
	"fox/aster"
	"fox/symbols"
	"strings"
)

// Calculating the approximate size category without including an embedded header within the object
func foxgcClassForSize(userBytes int) int {
	classSizes := []int{32, 64, 128, 256, 512, 1024, 2048, 4096}
	for idx, sz := range classSizes {
		if userBytes <= sz {
			return idx
		}
	}
	return -1 // A path needs significant customization later
}

// Check whether the type (or any of its nested fields) contains a pointer for foxGC to track
func typeHasPointers(t *symbols.Type) uint8 {
	if t == nil {
		return 0
	}
	if t.PtrDepth > 0 || t.Name == "string" {
		return 1
	}
	for _, f := range t.Fields {
		if f.Type != nil && typeHasPointers(f.Type) == 1 {
			return 1
		}
	}
	return 0
}

func (cg *Codegen) structHasPointers(sName string) int {
	structSym, exists := cg.symbolTable.Resolve(sName)
	if !exists || structSym == nil {
		return 0
	}

	for _, field := range structSym.Fields {
		if field.Type != nil && (field.Type.PtrDepth > 0 || field.Type.Name == "string") {
			return 1
		}
	}

	return 0
}

func (cg *Codegen) structPayloadSize(sName string) int {
	structSym, exists := cg.symbolTable.Resolve(sName)
	if !exists || structSym == nil {
		return 0
	}

	totalSize := 0
	for _, field := range structSym.Fields {
		fieldSize := 8
		if field.Type != nil {
			switch {
			case field.Type.PtrDepth > 0 || field.Type.Name == "string":
				fieldSize = 8
			case field.Type.Name == "int":
				fieldSize = 4
			case field.Type.Name == "bool":
				fieldSize = 1
			}
			if field.Type.IsArray && field.Type.Size > 0 {
				fieldSize *= field.Type.Size
			}
		}
		totalSize += fieldSize
	}

	if totalSize%8 != 0 {
		totalSize = ((totalSize / 8) + 1) * 8
	}
	return totalSize
}

// Generate a temporary structure configuration on the heap via the foxgc interface
// (linked to heap_alloc when allocation is enabled)
func (cg *Codegen) genHeapStructAlloc(t *symbols.Type, fields []aster.FieldInit) {
	cg.tmpCounter++
	tmpVar := fmt.Sprintf("_fox_tmp_%d", cg.tmpCounter)
	sizeBytes := t.Size
	if sizeBytes == 0 {
		sizeBytes = cg.structPayloadSize(t.Name)
	}
	_ = foxgcClassForSize(sizeBytes)
	_ = typeHasPointers(t)

	cg.sourceStream.WriteString("({ ")
	fmt.Fprintf(&cg.sourceStream, "%s* %s = (%s*)calloc(1, sizeof(%s)); ",
		t.Name, tmpVar, t.Name, t.Name)

	if len(fields) > 0 {
		fmt.Fprintf(&cg.sourceStream, "*%s = (%s){", tmpVar, t.Name)
		for i, field := range fields {
			fmt.Fprintf(&cg.sourceStream, ".%s = ", field.Name)
			cg.genExpr(field.Value)
			if i < len(fields)-1 {
				cg.sourceStream.WriteString(", ")
			}
		}
		cg.sourceStream.WriteString("}; ")
	}

	fmt.Fprintf(&cg.sourceStream, "%s; })", tmpVar)
}

func (cg *Codegen) calculateClassIndex(sName string) int {
	totalSize := cg.structPayloadSize(sName)
	classIdx := foxgcClassForSize(totalSize)
	if classIdx < 0 {
		return 8
	}
	return classIdx
}

func (cg *Codegen) mapType(foxType *symbols.Type) string {
	if foxType == nil {
		return "int32_t"
	}

	var cType string
	typeName := foxType.Name

	if strings.Contains(typeName, ".") {
		parts := strings.Split(typeName, ".")
		typeName = parts[0]
	}

	if strings.HasPrefix(typeName, "_Result_") {
		cType = typeName
	} else {
		switch typeName {
		case "int":
			cType = "int32_t"
		case "string":
			cType = "char*"
		case "bool":
			cType = "bool"
		default:
			cType = typeName
		}
	}

	for i := 0; i < foxType.PtrDepth; i++ {
		cType += "*"
	}

	return cType
}

func (cg *Codegen) findFunc(name string) *aster.Func {
	for _, decl := range cg.unit.Decls {
		if fn, ok := decl.(*aster.Func); ok && fn.FuncName == name {
			return fn
		}
	}
	return nil
}

func (cg *Codegen) writeIndent() {
	for i := 0; i < cg.indent; i++ {
		cg.sourceStream.WriteString("    ")
	}
}
