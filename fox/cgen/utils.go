package cgen

import (
	"fmt"
	"fox/aster"
	"fox/symbols"
	"strings"
)

// أضف هذه الدوال المساعدة في ملف cgen
func fgcClassForSize(userBytes int) int {
	totalNeeded := userBytes + 8 // 8 bytes for FoxHeader
	classSizes := []int{32, 64, 128, 256, 512, 1024, 2048, 4096}
	for idx, sz := range classSizes {
		if totalNeeded <= sz {
			return idx
		}
	}
	return -1 // يحتاج fgc_alloc_large
}

// فحص هل يحتوي النوع (أو أي من حقوله المتداخلة) على مؤشر ليقوم foxGC بتتبعه
func typeHasPointers(t *symbols.Type) uint8 {
	if t == nil {
		return 0
	}
	if t.PtrDepth > 0 {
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
		if field.Type.PtrDepth > 0 || field.Type.Name == "string" {
			return 1
		}
	}

	return 0
}

func (cg *Codegen) genHeapStructAlloc(t *symbols.Type, fields []aster.FieldInit) {
	cg.tmpCounter++
	tmpVar := fmt.Sprintf("_fox_tmp_%d", cg.tmpCounter)

	classIdx := fgcClassForSize(t.Size)
	hasPtrs := typeHasPointers(t)
	typeTag := 1 // يمكن ربطه برقم النوع لاحقاً

	cg.sourceStream.WriteString("({ ")
	if classIdx >= 0 {
		fmt.Fprintf(&cg.sourceStream, "%s* %s = (%s*)fgc_alloc(%d, %d, %d); ",
			t.Name, tmpVar, t.Name, classIdx, typeTag, hasPtrs)
	} else {
		fmt.Fprintf(&cg.sourceStream, "%s* %s = (%s*)fgc_alloc_large(sizeof(%s), %d, %d); ",
			t.Name, tmpVar, t.Name, t.Name, typeTag, hasPtrs)
	}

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
	structSym, exists := cg.symbolTable.Resolve(sName)
	if !exists || structSym == nil {
		return 0
	}

	totalSize := 0
	for _, field := range structSym.Fields {
		fieldSize := 0

		if field.Type.PtrDepth > 0 || field.Type.Name == "string" {
			fieldSize = 8
		} else if field.Type.Name == "int" {
			fieldSize = 4
		} else if field.Type.Name == "bool" {
			fieldSize = 1
		} else {
			fieldSize = 8
		}

		if field.Type.IsArray && field.Type.Size > 0 {
			fieldSize = fieldSize * field.Type.Size
		}

		totalSize += fieldSize
	}

	if totalSize%8 != 0 {
		totalSize = ((totalSize / 8) + 1) * 8
	}

	totalNeeded := totalSize + 8

	configurations := []int{32, 64, 128, 256, 512, 1024, 2048, 4096}
	for idx, maxCapacity := range configurations {
		if totalNeeded <= maxCapacity {
			return idx
		}
	}

	return 8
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
